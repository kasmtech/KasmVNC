/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Decisions of the Windows service and of capture recovery that do not
// need Windows: retry backoff, which session the worker belongs in, which
// desktops may share the clipboard, and command line quoting. Header-only
// and platform-neutral so the unit tests can exercise it on Linux.

#ifndef KASMWIN_SERVICEPOLICY_H
#define KASMWIN_SERVICEPOLICY_H

#include <stdint.h>

#include <string>
#include <vector>

namespace kasmwin {

  // Exponential backoff for an operation that keeps failing: capture
  // recovery after DXGI_ERROR_ACCESS_LOST, or restarting a worker that keeps
  // exiting. The first retry is immediate, so a single loss (mode change,
  // desktop switch) costs nothing; each further consecutive failure doubles
  // the wait up to maxMs. succeeded() starts over.
  class RetryBackoff {
  public:
    RetryBackoff(uint64_t initialMs, uint64_t maxMs)
      // 'initial' is declared before 'maximum', so it is already normalised.
      : initial(initialMs ? initialMs : 1), maximum(maxMs < initial ? initial : maxMs),
        count(0), nextAt(0) {}

    // Records a failure at time 'now' (milliseconds, any monotonic clock)
    // and schedules the next attempt.
    void failed(uint64_t now) {
      nextAt = now + delayFor(count);
      if (count < 64)
        count++;
    }
    void succeeded() { count = 0; nextAt = 0; }

    // Whether an attempt may be made at 'now'.
    bool due(uint64_t now) const { return now >= nextAt; }
    // Milliseconds until the next attempt is due (0 if it is due).
    uint64_t remaining(uint64_t now) const { return now >= nextAt ? 0 : nextAt - now; }
    unsigned failures() const { return count; }

    // Wait after the n-th consecutive failure (n = 0 for the first).
    uint64_t delayFor(unsigned n) const {
      if (n == 0)
        return 0;
      uint64_t d = initial;
      for (unsigned i = 1; i < n && d < maximum; i++)
        d *= 2;
      return d < maximum ? d : maximum;
    }

  private:
    uint64_t initial, maximum;
    unsigned count;
    uint64_t nextAt;
  };

  // Capture that Windows blocks far past its timeout. After a mode change
  // the Kasm virtual display can stop delivering frames while
  // AcquireNextFrame, asked to wait a few milliseconds, holds the thread
  // for seconds; the worker's one thread then serves no input and no new
  // connections. Two slow attempts in a row mark the output stalled: it is
  // then tried only after a pause, doubling from initialMs to maxMs, until
  // an attempt returns in time.
  class CaptureStall {
  public:
    enum class Change { None, Began, Ended };

    CaptureStall(uint64_t slowMs = 1000, uint64_t initialMs = 1000, uint64_t maxMs = 10000)
      : slow(slowMs), initial(initialMs ? initialMs : 1),
        maximum(maxMs < initial ? initial : maxMs), delay(initial) {}

    // Whether to attempt capture at 'now' (milliseconds, monotonic).
    bool due(uint64_t now) const { return !isStalled || now >= nextAt; }
    bool stalled() const { return isStalled; }

    // Records an attempt that ended at 'now' and took 'tookMs'.
    Change attempted(uint64_t now, uint64_t tookMs) {
      if (tookMs < slow) {
        slowRun = 0;
        if (!isStalled)
          return Change::None;
        isStalled = false;
        delay = initial;
        nextAt = 0;
        return Change::Ended;
      }
      if (slowRun < 2)
        slowRun++;
      if (!isStalled && slowRun < 2)
        return Change::None;
      const bool began = !isStalled;
      isStalled = true;
      nextAt = now + delay;
      delay = delay * 2 < maximum ? delay * 2 : maximum;
      return began ? Change::Began : Change::None;
    }

  private:
    uint64_t slow, initial, maximum, delay;
    uint64_t nextAt = 0;
    unsigned slowRun = 0;
    bool isStalled = false;
  };

  // What the service does with its worker, given the console session.
  enum class WorkerAction {
    None,     // keep things as they are
    Start,    // no worker: start one in the console session
    Restart,  // the worker is in another session: stop it, start a new one
    Stop,     // no usable console session: stop the worker
  };

  // WTSGetActiveConsoleSessionId() returns this while the console is
  // between sessions (logoff, fast user switching).
  const uint32_t NoConsoleSession = 0xFFFFFFFFu;

  // Session 0 is the services' session: it has no interactive desktop, so a
  // worker never runs there.
  inline WorkerAction decideWorker(bool workerRunning, uint32_t workerSession,
                                   uint32_t consoleSession)
  {
    const bool usable = consoleSession != NoConsoleSession && consoleSession != 0;
    if (!usable)
      return workerRunning ? WorkerAction::Stop : WorkerAction::None;
    if (!workerRunning)
      return WorkerAction::Start;
    return workerSession == consoleSession ? WorkerAction::None : WorkerAction::Restart;
  }

  // A worker exit Windows caused, not the worker: the session it ran in
  // was signed out or torn down (DBG_TERMINATE_PROCESS), or it got the
  // console's close or logoff signal (STATUS_CONTROL_C_EXIT). Not reported
  // as a worker failure; the restart backoff still applies, so a session
  // that keeps ending the worker does not make it spin.
  inline bool endedByWindows(uint32_t exitCode)
  {
    return exitCode == 0x40010004u || exitCode == 0xC000013Au;
  }

  inline bool sameDesktopName(const std::string& a, const char* b)
  {
    size_t n = 0;
    for (; b[n]; n++) {
      if (n >= a.size())
        return false;
      char x = a[n], y = b[n];
      if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
      if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
      if (x != y)
        return false;
    }
    return n == a.size();
  }

  // The clipboard is shared only while the user's own desktop ("Default")
  // has the input. On Winlogon (sign-in, lock screen, Ctrl+Alt+Del, the
  // UAC prompt), the screen saver's desktop or an unknown one it stays off,
  // so nothing crosses between the signed-in user and whoever sits at the
  // sign-in screen.
  inline bool clipboardAllowedOnDesktop(const std::string& name)
  {
    return sameDesktopName(name, "Default");
  }

  // The desktops Windows protects from the signed-in user's programs.
  inline bool isSecureDesktop(const std::string& name)
  {
    return sameDesktopName(name, "Winlogon") || sameDesktopName(name, "Screen-saver");
  }

  // Quotes one argument so that CommandLineToArgvW and the C runtime
  // read it back unchanged.
  // Who may connect to a worker. A worker shows exactly one Windows
  // session. owner: the SID of the account signed in to it, empty while it
  // shows the sign-in screen. user: the SID of the web login's Windows
  // account, empty when the login is not a Windows account. Nobody watches
  // or drives another account's session, whatever their KasmVNC role;
  // anyone who authenticated may see the sign-in screen, to sign in there
  // or through single sign-on.
  //
  // switchable: the owner's session may be switched away from (see
  // userSwitchable()). Then any Windows account may connect, to see the lock
  // screen and switch user, as anyone at a locked PC may.
  inline bool consoleAccessAllowed(const std::vector<unsigned char>& owner,
                                   const std::vector<unsigned char>& user,
                                   bool switchable = false)
  {
    return owner.empty() || (!user.empty() && (owner == user || switchable));
  }

  // Whether another account may switch user away from the session's owner:
  // single sign-on is on (it signs the other account in), the session is
  // locked (nobody is using it) and none of the owner's web connections is
  // open. The owner's programs keep running in the disconnected session.
  inline bool userSwitchable(bool ssoOn, bool locked, unsigned ownerClients)
  {
    return ssoOn && locked && ownerClients == 0;
  }

  // Locks the session once the web connections that used it have been gone
  // for a grace period, so a desktop a browser left behind does not stay
  // unlocked on the console (single sign-on unlocks it again at the next
  // login). Only a session some web connection used is locked: someone
  // working at the PC itself, with no browser ever connected, is left alone.
  // The grace period lets a page reload reconnect without a lock.
  class IdleLock {
  public:
    explicit IdleLock(uint64_t graceMs) : grace(graceMs) {}

    // Call periodically. clients: authenticated web connections now.
    // signedIn: an account is signed in to the session; locked: the session
    // is locked. Returns true once, when the session should be locked now.
    bool update(uint64_t now, unsigned clients, bool signedIn, bool locked) {
      if (!signedIn || locked) {
        used = pending = false;
        return false;
      }
      if (clients > 0) {
        used = true;
        pending = false;
        return false;
      }
      if (!used)
        return false;
      if (!pending) {
        pending = true;
        deadline = now + grace;
      }
      if (now < deadline)
        return false;
      used = pending = false;
      return true;
    }

  private:
    uint64_t grace;
    bool used = false;      // a web connection used the signed-in session
    bool pending = false;   // the last one closed; deadline is set
    uint64_t deadline = 0;
  };

  inline std::string quoteArgument(const std::string& arg)
  {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos)
      return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
      if (c == '\\') {
        backslashes++;
        continue;
      }
      if (c == '"') {
        // Backslashes before a quote are doubled, plus one for the quote.
        out.append(backslashes * 2 + 1, '\\');
        out += '"';
      } else {
        out.append(backslashes, '\\');
        out += c;
      }
      backslashes = 0;
    }
    // Before the closing quote they are doubled too.
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
  }

}

#endif

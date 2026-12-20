/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

// -=- ConnectionQuery.h
//
// The "query connect" prompt (QueryConnect, YAML
// user_session.concurrent_connections_prompt), decided in the browser.
//
// When a new connection has authenticated and other users are already in
// the session, the server asks the connected web clients that may decide
// (see VNCSConnectionST::mayAnswerConnectionQuery) to accept or reject it.
// This class is the platform-neutral state machine; it knows nothing about
// sockets, X11 or Windows. VNCServerST owns one and feeds it events.
//
// Policy:
//  - No other user connected: accept without a prompt (there is nobody to
//    ask, and nobody whose session is being joined).
//  - Other users connected, but none of them may answer: reject.
//  - One request at a time. A second request while one is pending is
//    rejected, as the X11 dialog did: the state stays bounded and a stream
//    of connection attempts cannot stack prompts on the user's screen.
//  - The first valid answer from any eligible client decides; the other
//    clients' prompts are closed.
//  - Timeout: reject. Last eligible answerer gone: reject. Requester gone:
//    the prompts are withdrawn.

#ifndef __RFB_CONNECTIONQUERY_H__
#define __RFB_CONNECTIONQUERY_H__

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rfb {

  class ConnectionQuery {
  public:
    // Flags carried to the clients with a request.
    static constexpr uint8_t FlagDisconnectsOthers = 0x01; // accepting closes the existing sessions

    // Why a prompt closed; sent to the clients (wire values, never renumber).
    enum class CloseReason : uint8_t {
      Accepted = 0,     // a user accepted
      Rejected = 1,     // a user rejected
      TimedOut = 2,     // nobody answered in time
      Withdrawn = 3,    // the requester disconnected
      NoAnswerer = 4,   // the last client able to answer left
    };

    struct Request {
      uint32_t id;
      std::string user;
      std::string address;
      uint8_t flags;
    };

    // A connected client that may be asked. Implemented by
    // VNCSConnectionST; a fake in the unit tests.
    struct Answerer {
      virtual ~Answerer() = default;
      // Whether this client may decide now (authenticated, supports the
      // prompt, holds the right permission). Checked on every use.
      virtual bool mayAnswerConnectionQuery() = 0;
      virtual void showConnectionQuery(const Request& req, uint32_t remainingMs) = 0;
      virtual void closeConnectionQuery(uint32_t id, CloseReason why) = 0;
    };

    enum class Result { Accept, Reject, Pending };

    // decide(requester, accept, reason) is called once for every query
    // that returned Pending, unless the requester went away first. It is
    // called after the broker has cleared its state, so it may re-enter.
    using Decide = std::function<void(const void* requester, bool accept,
                                      const char* reason)>;
    // Monotonic milliseconds.
    using Clock = std::function<uint64_t()>;

    explicit ConnectionQuery(Decide decide, Clock clock = Clock());

    // A connection has authenticated and must be approved. 'requester' is an
    // opaque identity passed back to decide(). 'othersConnected' is the number
    // of other authenticated clients; 'candidates' those of them that may be
    // asked. On Reject, 'reason' says why.
    Result query(const void* requester, const std::string& user,
                 const std::string& address, uint8_t flags,
                 unsigned timeoutMs, int othersConnected,
                 const std::vector<Answerer*>& candidates,
                 std::string& reason);

    // A client became able to answer (e.g. it just announced support):
    // it gets the pending prompt with the time left.
    void offer(Answerer* a);

    // A client answered. Ignored (false) when nothing is pending, the id is
    // stale, or the client is not one that was asked / may no longer answer.
    bool answer(Answerer* from, uint32_t id, bool accept);

    // A client disconnected or lost the right to answer.
    void answererGone(Answerer* a);

    // The connection waiting for approval disconnected.
    void requesterGone(const void* requester);

    // Rejects the pending request if its time is up. Call from a timer.
    void checkTimeout();

    // Milliseconds until the pending request times out; -1 when idle.
    int msUntilTimeout() const;

    bool pending() const { return pending_; }
    uint32_t pendingId() const { return pending_ ? req.id : 0; }
    size_t answererCount() const { return answerers.size(); }

    static const char* reasonText(CloseReason why);

  private:
    void finish(CloseReason why);
    bool asked(const Answerer* a) const;

    Decide decide;
    Clock clock;
    bool pending_{false};
    bool inQuery{false};
    const void* requester{nullptr};
    Request req{};
    uint64_t deadline{0};
    uint32_t nextId{0};
    std::vector<Answerer*> answerers;
  };

}

#endif

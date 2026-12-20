/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// kasmvncserver.exe - KasmVNC server for the interactive Windows desktop.
//
// Configuration follows the Linux model: layered kasmvnc.yaml files are read
// with the native C++ launcher code (unix/vncserver-native/config.cxx) and
// turned into the same parameters Xvnc takes, then command line parameters
// (Xvnc syntax, e.g. -websocketPort 6901 -sslOnly 0) override them.

#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <filesystem>
#include <iostream>
#include <thread>
#include <set>
#include <string>
#include <vector>

#include <openssl/evp.h>
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <network/TcpSocket.h>
#include <network/iceip.h>
#include <network/internalsock_win32.h>
#include <network/jwt.h>
#include <rfb/Configuration.h>
#include <rfb/LogWriter.h>
#include <rfb/Logger_file.h>
#include <rfb/Logger_stdio.h>
#include <rfb/SSecurityVncAuth.h>
#include <rfb/ServerCore.h>
#include <rfb/Watermark.h>
#include <rfb/encoders/EncoderProbe.h>
#include <rfb/encoders/SupportedVideoEncoders.h>
#include <rfb/ffmpeg.h>
#include <rfb/unixRelayLimits.h>
#include <rfb/util.h>

#include "../../unix/vncserver-native/config.h"
#include "CrashHandler.h"
#include "EventLog.h"
#include "Policy.h"
#include "PolicyRegistry.h"
#include "Service.h"
#include "Setup.h"
#include "SsoBroker.h"
#include "WinDesktop.h"

#include <sstream>

namespace fs = std::filesystem;
using namespace rfb;

static LogWriter vlog("main");

// How this process was started.
enum class RunMode {
  Interactive,  // by a user, shares the desktop it runs in
  Service,      // -RunAsService: the service process, session 0
  Worker,       // -ServiceWorker: started by the service in the console session
};
static RunMode runMode = RunMode::Interactive;

static bool underService() { return runMode != RunMode::Interactive; }

///////////////////////////////////////////////////////////////////////////
// Globals that common/ expects the server binary to provide (Xvnc defines
// them in vncExtInit.cc / xvnc.c).

extern "C" {
  int wakeuppipe[2] = { -1, -1 };
  char unixrelaynames[MAX_UNIX_RELAYS][MAX_UNIX_RELAY_NAME_LEN];
  char* extra_headers = NULL;
  unsigned extra_headers_len = 0;
}

BoolParameter disablebasicauth("DisableBasicAuth",
                               "Disable basic auth for websockets", false);

// Xvnc-compatible listener parameters
static IntParameter websocketPort("websocketPort",
                                  "websocket port to listen for", 6800);
static StringParameter interfaceParam("interface",
                                      "listen on the specified network address",
                                      "all");
static StringParameter cert("cert",
                            "SSL pem cert to use for websocket connections", "");
static StringParameter certkey("key",
                               "SSL pem key to use for websocket connections "
                               "(if separate)", "");
static BoolParameter sslonly("sslOnly", "Require SSL for websockets", false);
static BoolParameter localhostOnly("localhost",
                                   "Only allow connections from localhost",
                                   false);
static StringParameter desktopName("desktop", "Name of VNC desktop", "");
static IntParameter outputIndex("Output",
                                "Index of the monitor to share (0 = first)", 0);
static StringParameter sessionModeParam("SessionMode",
                                        "How the desktop is provided: auto "
                                        "(virtual_display if the Kasm Virtual "
                                        "Display driver is installed, otherwise "
                                        "console), console (share the physical "
                                        "console session), virtual_display "
                                        "(Kasm Virtual Display driver, one "
                                        "monitor per client screen) or "
                                        "multi_session (not implemented yet)",
                                        "auto");

extern StringParameter httpDir;

static volatile kasmwin::WinDesktop* g_desktop = NULL;

///////////////////////////////////////////////////////////////////////////

static bool addExtraHeader(const char* arg)
{
  const char* sep = strchr(arg, '=');
  if (!sep || sep == arg || !sep[1])
    return false;
  std::string line(arg, sep);
  line += ": ";
  line += sep + 1;
  line += "\r\n";
  char* grown = (char*)realloc(extra_headers, extra_headers_len + line.size() + 1);
  if (!grown)
    return false;
  extra_headers = grown;
  memcpy(extra_headers + extra_headers_len, line.c_str(), line.size() + 1);
  extra_headers_len += (unsigned)line.size();
  return true;
}

static bool isBoolValue(const char* v)
{
  static const char* const values[] = { "0", "1", "true", "false", "yes", "no" };
  for (const char* b : values)
    if (!_stricmp(v, b))
      return true;
  return false;
}

// Applies Xvnc-style arguments. Returns false on a fatal error.
static bool applyArgs(const std::vector<std::string>& args, bool fromYaml)
{
  for (size_t i = 0; i < args.size(); i++) {
    const std::string& a = args[i];
    if (a.empty() || a[0] == ':')
      continue;                       // X display number
    if (a[0] != '-') {
      vlog.error("Unexpected argument %s", a.c_str());
      return false;
    }
    std::string name = a.substr(a[1] == '-' ? 2 : 1);
    std::string value;
    bool haveValue = false;

    size_t eq = name.find('=');
    if (eq != std::string::npos) {
      value = name.substr(eq + 1);
      name = name.substr(0, eq);
      haveValue = true;
    }

    if (name == "http-header") {
      if (i + 1 >= args.size() || !addExtraHeader(args[++i].c_str())) {
        vlog.error("Invalid -http-header");
        return false;
      }
      continue;
    }
    if (name == "config" || name == "noconfig") {
      if (name == "config")
        i++;
      continue;                       // handled in main()
    }

    VoidParameter* p = Configuration::getParam(name.c_str());
    if (!p) {
      bool skip = kasmwin::linuxOnlyOptions().count(name) != 0;
      if (!skip)
        vlog.error("Unknown parameter %s", name.c_str());
      // Skip its value too, if it has one.
      if (!haveValue && i + 1 < args.size() && args[i + 1][0] != '-')
        i++;
      if (skip)
        continue;
      if (fromYaml)
        continue;
      return false;
    }

    if (!haveValue) {
      if (p->isBool()) {
        if (i + 1 < args.size() && isBoolValue(args[i + 1].c_str()))
          value = args[++i];
        else
          value = "1";
      } else if (i + 1 < args.size()) {
        value = args[++i];
      } else {
        vlog.error("Parameter %s needs a value", name.c_str());
        return false;
      }
    }

    if (!p->setParam(value.c_str())) {
      vlog.error("Invalid value %s for %s", value.c_str(), name.c_str());
      return false;
    }
  }
  return true;
}

static std::string envOr(const char* name, const char* fallback)
{
  const char* v = getenv(name);
  return v && *v ? v : fallback;
}

static fs::path exeDir()
{
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(NULL, buf, MAX_PATH);
  return fs::path(std::wstring(buf, n)).parent_path();
}

// Where the server keeps its certificate, VncAuth placeholder, TURN
// credential and crash dumps: per user, or for the service the locked-down
// %ProgramData%\KasmVNC (see Service.h).
static fs::path dataDir()
{
  if (underService())
    return fs::path(kasmwin::serviceDataDir());
  return fs::path(envOr("LOCALAPPDATA", ".")) / "KasmVNC";
}

static fs::path machineConfig()
{
  return fs::path(envOr("ProgramData", "C:\\ProgramData")) / "KasmVNC" /
         "kasmvnc.yaml";
}

// What the last configuration load found, for the caller to report.
struct LoadOutcome {
  std::string error;         // empty on success
  bool policyError = false;  // the error is an invalid policy value
  kasmwin::PolicyResult policy;
  std::vector<std::string> policyArgs;  // the policy-set arguments, re-applied last
  std::set<std::string> lockedParameters;  // the policy parameters made immutable
};

// The launcher's validation prints to std::cerr. Collect it, so the
// service (which has no console) can log it and put it in the Event Log.
struct CerrCapture {
  std::ostringstream text;
  std::streambuf* saved;
  CerrCapture() : saved(std::cerr.rdbuf(text.rdbuf())) {}
  ~CerrCapture() { std::cerr.rdbuf(saved); }
};

static std::string trimmed(std::string s)
{
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
    s.pop_back();
  return s;
}

static bool yamlArgsInner(const std::vector<std::string>& cli,
                          std::vector<std::string>& out, LoadOutcome& outcome);

// Loads kasmvnc.yaml layers with the launcher, puts Group Policy on top
// (Policy.h) and returns the derived arguments. Parameters the user gave
// on the command line suppress their YAML equivalents, as on Linux, but
// not the policy-set ones.
static bool yamlArgs(const std::vector<std::string>& cli,
                     std::vector<std::string>& out, LoadOutcome& outcome)
{
  bool ok;
  std::string captured;
  {
    CerrCapture capture;
    ok = yamlArgsInner(cli, out, outcome);
    captured = trimmed(capture.text.str());
  }
  if (!captured.empty()) {
    std::istringstream lines(captured);
    std::string line;
    while (std::getline(lines, line))
      if (!line.empty()) {
        if (ok)
          vlog.info("%s", line.c_str());
        else
          vlog.error("%s", line.c_str());
      }
  }
  if (!ok && outcome.error.empty())
    outcome.error = captured.empty() ? "invalid configuration" : captured;
  return ok;
}

static bool yamlArgsInner(const std::vector<std::string>& cli,
                          std::vector<std::string>& out, LoadOutcome& outcome)
{
  // The service has no user: %ProgramData%\KasmVNC\kasmvnc.yaml is the
  // last layer, and the one the launcher treats as the user's.
  std::string userConfig = underService()
    ? machineConfig().string()
    : (fs::path(envOr("USERPROFILE", ".")) / ".vnc" / "kasmvnc.yaml").string();
  std::vector<std::string> files;
  std::string configList;
  bool noconfig = false;
  for (size_t i = 0; i < cli.size(); i++) {
    if (cli[i] == "-config" && i + 1 < cli.size())
      configList = cli[i + 1];
    if (cli[i] == "-noconfig")
      noconfig = true;
  }

  // -noconfig skips the YAML files, never the policy.
  if (noconfig) {
  } else if (!configList.empty()) {
    size_t start = 0;
    while (start <= configList.size()) {
      size_t comma = configList.find(',', start);
      std::string f = configList.substr(start, comma - start);
      if (!f.empty())
        files.push_back(f);
      if (comma == std::string::npos)
        break;
      start = comma + 1;
    }
  } else {
    fs::path dir = exeDir();
    std::error_code ec;
    for (const char* name : { "kasmvnc_defaults.yaml", "kasmvnc_windows.yaml" })
      if (fs::exists(dir / name, ec))
        files.push_back((dir / name).string());
    // Once the service is installed only SYSTEM and Administrators can
    // read it; a server started by another user then skips it.
    fs::path global = machineConfig();
    if (!underService() && fs::exists(global, ec))
      files.push_back(global.string());
    files.push_back(userConfig);
  }

  try {
    launcher::Config config;
    config.load(files, userConfig);
    config.environment(false, true);

    // Policy is the top layer, applied after the environment so its
    // values are taken literally (no ${...} interpolation).
    outcome.policy = kasmwin::applyPolicies(kasmwin::RegistryPolicySource(), config);
    if (!outcome.policy.ok()) {
      outcome.policyError = true;
      for (const std::string& e : outcome.policy.errors) {
        vlog.error("%s", e.c_str());
        outcome.error += (outcome.error.empty() ? "" : "\n") + e;
      }
      return false;
    }

    std::set<std::string> supplied;
    for (const std::string& a : cli)
      if (!a.empty() && a[0] == '-')
        supplied.insert(a.substr(0, a.find('=')));
    // A policy-set option is derived even if given on the command line.
    for (auto it = supplied.begin(); it != supplied.end();) {
      bool locked = false;
      for (const std::string& p : outcome.policy.policyParameters)
        locked |= _stricmp(it->c_str() + (it->size() > 1 && (*it)[1] == '-' ? 2 : 1), p.c_str()) == 0;
      it = locked ? supplied.erase(it) : std::next(it);
    }
    try {
      config.validate(true, true, launcher::cliParameters(cli));
    } catch (launcher::Exit&) {
      // Name the policy if one of its values is what failed.
      if (!outcome.policy.applied.empty())
        std::cerr << "Group Policy values in effect (HKLM\\" << kasmwin::policyKey
                  << "): " << outcome.policy.summary() << "\n";
      throw;
    }

    char host[256] = "windows";
    gethostname(host, sizeof(host));
    launcher::Context ctx;
    ctx.display = 1;
    ctx.windowsServer = true;
    ctx.desktop = underService()
      ? std::string(host)
      : std::string(host) + " (" + envOr("USERNAME", "user") + ")";
    ctx.turnCredentialFile = underService()
      ? (dataDir() / "turn-credential").string()
      : (fs::path(envOr("USERPROFILE", ".")) / ".vnc" / "turn-credential").string();

    const std::vector<launcher::Argument> derived = launcher::arguments(config, ctx, supplied);
    for (const launcher::Argument& a : derived)
      out.push_back(a.value);
    outcome.policyArgs = kasmwin::argumentsFor(derived, outcome.policy.policyParameters);

    // The launcher passes the TURN credential through a file.
    const launcher::Node& turn = config.get("network.udp.turn_credential");
    if (turn.kind == launcher::Node::Kind::Scalar && !turn.text.empty()) {
      fs::create_directories(fs::path(ctx.turnCredentialFile).parent_path());
      FILE* f = fopen(ctx.turnCredentialFile.c_str(), "wb");
      if (f) {
        fwrite(turn.text.data(), 1, turn.text.size(), f);
        fclose(f);
      }
    }
  } catch (launcher::Exit&) {
    return false;
  } catch (std::exception& e) {
    vlog.error("Configuration error: %s", e.what());
    outcome.error = std::string("Configuration error: ") + e.what();
    return false;
  }
  return true;
}

// Creates a self-signed certificate when the configured one is missing
// and lives in the per-user KasmVNC directory (the Windows stand-in for
// the distro's snakeoil certificate).
// The RFB VncAuth step uses the fixed placeholder password the native Linux
// launcher writes to ~/.vnc/passwd; access is controlled by BasicAuth. Do
// the same when no password file was given.
static void ensureVncPasswordFile()
{
  rfb::StringParameter* param = &rfb::SSecurityVncAuth::vncAuthPasswdFile;
  char* current = param->getData();
  const bool set = current && *current;
  delete[] current;
  if (set)
    return;

  fs::path dir = dataDir();
  fs::path file = dir / "passwd";
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (!fs::exists(file, ec) || fs::file_size(file, ec) != 8) {
    static const char placeholder[8] = {'\x5a', '\xb2', '\xcd', '\xc0',
                                        '\xba', '\xdc', '\xaf', '\x13'};
    FILE* f = fopen(file.string().c_str(), "wb");
    if (!f) {
      vlog.error("Cannot write %s", file.string().c_str());
      return;
    }
    fwrite(placeholder, 1, sizeof(placeholder), f);
    fclose(f);
  }
  param->setParam(file.string().c_str());
}

static void ensureCertificate()
{
  std::string certPath = (const char*)cert;
  std::error_code ec;
  // An empty file is what an interrupted earlier attempt leaves behind.
  if (certPath.empty() || (fs::exists(certPath, ec) && fs::file_size(certPath, ec) > 0))
    return;
  fs::path own = dataDir();
  if (fs::path(certPath).parent_path() != own)
    return;

  vlog.info("Creating self-signed certificate %s", certPath.c_str());
  fs::create_directories(own);

  EVP_PKEY* key = EVP_RSA_gen(2048);
  X509* x = X509_new();
  if (!key || !x) {
    EVP_PKEY_free(key);
    X509_free(x);
    return;
  }
  ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL));
  X509_gmtime_adj(X509_getm_notBefore(x), 0);
  X509_gmtime_adj(X509_getm_notAfter(x), 3650L * 24 * 3600);
  X509_set_pubkey(x, key);
  X509_NAME* name = X509_get_subject_name(x);
  X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                             (const unsigned char*)"kasmvnc", -1, -1, 0);
  X509_set_issuer_name(x, name);
  X509_sign(x, key, EVP_sha256());

  // A BIO, not a CRT FILE*: the OpenSSL DLL has its own C runtime.
  // Written to a temporary file and renamed, so a crash cannot leave a
  // truncated certificate in place.
  const std::string tmpPath = certPath + ".tmp";
  BIO* out = BIO_new_file(tmpPath.c_str(), "wb");
  if (out) {
    const bool ok = PEM_write_bio_PrivateKey(out, key, NULL, NULL, 0, NULL, NULL) &&
                    PEM_write_bio_X509(out, x);
    BIO_free(out);
    if (ok)
      fs::rename(tmpPath, certPath, ec);
    if (!ok || ec) {
      vlog.error("Cannot write %s", certPath.c_str());
      fs::remove(tmpPath, ec);
    }
  } else {
    vlog.error("Cannot write %s", certPath.c_str());
  }
  X509_free(x);
  EVP_PKEY_free(key);
}

static std::atomic<bool> g_stop(false);

static void requestStop()
{
  g_stop = true;
  if (g_desktop)
    ((kasmwin::WinDesktop*)g_desktop)->requestStop();
}

static BOOL WINAPI consoleHandler(DWORD)
{
  requestStop();
  return TRUE;
}

static void usage(const char* prog)
{
  fprintf(stderr,
          "Usage: %s [-config a.yaml,b.yaml | -noconfig] [-Output N] "
          "[-SessionMode auto|console|virtual_display] "
          "[-<param> <value> ...]\n"
          "       %s -InstallService | -UninstallService | -StartService | "
          "-StopService | -ConfigureService\n"
          "       %s -InstallCredentialProvider | -UninstallCredentialProvider\n"
          "       %s -InstallDriver [folder] | -UninstallDriver | "
          "-CreateGroups | -RemoveGroups\n\n"
          "Without -config, these files are read in order when present:\n"
          "  <install dir>\\kasmvnc_defaults.yaml, kasmvnc_windows.yaml\n"
          "  %%ProgramData%%\\KasmVNC\\kasmvnc.yaml\n"
          "  %%USERPROFILE%%\\.vnc\\kasmvnc.yaml (not for the service)\n\n"
          "The service (run from an elevated prompt) shares the console, "
          "including the\nsign-in screen; its settings, certificate and "
          "logins live in\n%%ProgramData%%\\KasmVNC.\n\n"
          "Parameters:\n", prog, prog, prog, prog);
  Configuration::listParams(79, 14);
}

// Variables the YAML files refer to: the shared defaults use ${HOME}, the
// Windows overrides locate the bundled web client through
// ${KASMVNC_INSTALL_DIR} and the certificate through ${KASMVNC_DATA_DIR}.
// Under the service HOME is the data directory, so the web logins are
// %ProgramData%\KasmVNC\.kasmpasswd.
static void setConfigEnvironment()
{
  if (underService()) {
    _putenv_s("KASMVNC_DATA_DIR", dataDir().string().c_str());
    _putenv_s("HOME", dataDir().string().c_str());
  } else {
    if (!getenv("KASMVNC_DATA_DIR"))
      _putenv_s("KASMVNC_DATA_DIR", dataDir().string().c_str());
    if (!getenv("HOME"))
      _putenv_s("HOME", envOr("USERPROFILE", ".").c_str());
  }
  if (!getenv("KASMVNC_INSTALL_DIR") || underService())
    _putenv_s("KASMVNC_INSTALL_DIR", exeDir().generic_string().c_str());
}

// Parameters the service process reads. A reload (policy change) starts
// them from their defaults, so a removed policy or YAML key does not
// leave its old value behind.
static void resetServiceParameters()
{
  for (const char* name : { "SessionMode", "VirtualDisplaySize", "VirtualDisplayGpu",
                            "VirtualDisplayWatchdog" }) {
    VoidParameter* p = Configuration::getParam(name);
    if (!p)
      continue;
    char* def = p->getDefaultStr();
    if (def) {
      p->setParam(def);
      delete[] def;
    }
  }
}

// YAML first, then the command line, then the Group Policy values again
// on top, then the checks the YAML validation cannot make. With 'lock'
// the policy-set parameters become immutable (see parametersToLock()):
// nothing after this, the browser client included, can change them.
// Returns false on a fatal
// error, described in outcome.error.
static bool loadConfiguration(const std::vector<std::string>& cli,
                              const char* prog,
                              kasmwin::SessionMode& sessionMode,
                              LoadOutcome& outcome, bool lock)
{
  std::vector<std::string> fromYaml;
  if (!yamlArgs(cli, fromYaml, outcome))
    return false;
  if (!applyArgs(fromYaml, true) || !applyArgs(cli, false) ||
      !applyArgs(outcome.policyArgs, true)) {
    if (!underService())
      fprintf(stderr, "Run %s -help for the parameter list.\n", prog);
    outcome.error = "Invalid parameter (see the log)";
    return false;
  }
  if (!outcome.policy.applied.empty())
    vlog.info("Group Policy (HKLM\\%s): %s", kasmwin::policyKey,
              outcome.policy.summary().c_str());
  // With client overrides allowed, a policy-set rendering setting is only
  // the initial value: the browser may still adjust it.
  outcome.lockedParameters = kasmwin::parametersToLock(
      outcome.policy.policyParameters, !rfb::Server::ignoreClientSettingsKasm);
  if (lock) {
    for (const std::string& name : outcome.lockedParameters) {
      VoidParameter* p = Configuration::getParam(name.c_str());
      if (p)
        p->setImmutable();
    }
  }

  // The command line bypasses the YAML validation, so check the mode here.
  if (!kasmwin::parseSessionMode(sessionModeParam, sessionMode)) {
    vlog.error("Invalid value %s for %s: must be auto, console, virtual_display "
               "or multi_session", (const char*)sessionModeParam,
               sessionModeParam.getName());
    outcome.error = std::string("Invalid session mode ") + (const char*)sessionModeParam;
    return false;
  }
  if (!kasmwin::sessionModeImplemented(sessionMode)) {
    vlog.error("Session mode %s is not implemented yet; console and "
               "virtual_display are available",
               kasmwin::sessionModeName(sessionMode));
    outcome.error = std::string("Session mode ") + kasmwin::sessionModeName(sessionMode) +
                    " is not implemented yet";
    return false;
  }
  // auto: the virtual display when its driver is in the driver store.
  // An explicit virtual_display without the driver cannot work, so it is a
  // configuration error with the fix in the message, not a retry loop.
  const bool driverInstalled = kasmwin::setup::driverInstalled();
  const kasmwin::SessionMode configured = sessionMode;
  sessionMode = kasmwin::resolveSessionMode(sessionMode, driverInstalled);
  if (configured == kasmwin::SessionMode::Auto)
    vlog.info("Session mode auto: %s (the Kasm Virtual Display driver is %sinstalled)",
              kasmwin::sessionModeName(sessionMode), driverInstalled ? "" : "not ");
  else if (sessionMode == kasmwin::SessionMode::VirtualDisplay && !driverInstalled) {
    outcome.error = "Session mode virtual_display needs the Kasm Virtual Display driver, which is "
                    "not installed. Install KasmVNC with the Virtual Display feature (or run "
                    "kasmvncserver.exe -InstallDriver), or set windows.session_mode to auto or console";
    vlog.error("%s", outcome.error.c_str());
    return false;
  }
  return true;
}

static std::string joined(const std::set<std::string>& names)
{
  std::string out;
  for (const std::string& n : names)
    out += (out.empty() ? "" : ", ") + n;
  return out;
}

// Interactive server: report what was loaded (the service reports for
// its workers, see Service.cxx).
static void reportLoad(const LoadOutcome& outcome, bool ok)
{
  if (!ok) {
    if (outcome.policyError)
      kasmwin::events::policyInvalid(outcome.error);
    else
      kasmwin::events::configurationError(outcome.error);
    return;
  }
  if (!outcome.policy.applied.empty())
    kasmwin::events::policyApplied(outcome.policy.summary(),
                                   joined(outcome.lockedParameters));
}

// Certificate checks for the Admin channel: missing or unreadable files,
// expiry, self-signed. Never logs key material.
static void checkCertificate()
{
  const std::string certPath = (const char*)cert;
  std::string keyPath = (const char*)certkey;
  if (keyPath.empty())
    keyPath = certPath;
  if (certPath.empty()) {
    if (sslonly)
      kasmwin::events::certificateError("(none)", "TLS is required but no certificate is configured");
    return;
  }

  BIO* in = BIO_new_file(certPath.c_str(), "rb");
  X509* x = in ? PEM_read_bio_X509(in, NULL, NULL, NULL) : NULL;
  BIO_free(in);
  if (!x) {
    kasmwin::events::certificateError(certPath, "the file is missing or holds no PEM certificate");
    return;
  }
  in = BIO_new_file(keyPath.c_str(), "rb");
  // A NULL callback with an empty passphrase: no prompt, and an encrypted
  // key simply fails to load.
  EVP_PKEY* key = in ? PEM_read_bio_PrivateKey(in, NULL, NULL, (void*)"") : NULL;
  BIO_free(in);
  if (!key)
    kasmwin::events::certificateError(keyPath, "no unencrypted PEM private key could be read");
  else if (X509_check_private_key(x, key) != 1)
    kasmwin::events::certificateError(keyPath, "the private key does not match the certificate");
  EVP_PKEY_free(key);

  int days = 0, secs = 0;
  const ASN1_TIME* notAfter = X509_get0_notAfter(x);
  char until[64] = "";
  BIO* mem = BIO_new(BIO_s_mem());
  if (mem) {
    ASN1_TIME_print(mem, notAfter);
    int n = BIO_read(mem, until, sizeof(until) - 1);
    until[n > 0 ? n : 0] = '\0';
    BIO_free(mem);
  }
  if (ASN1_TIME_diff(&days, &secs, NULL, notAfter)) {
    if (days < 0 || (days == 0 && secs <= 0))
      kasmwin::events::certificateError(certPath, std::string("the certificate expired on ") + until);
    else if (days < 30)
      kasmwin::events::certificateExpiring(certPath, (uint32_t)days, until);
  }
  if (X509_check_issued(x, x) == X509_V_OK)
    kasmwin::events::certificateSelfSigned(certPath);
  X509_free(x);
}

// The level of the Log parameter ("*:stdout:30" -> 30), for the service's
// own file log.
static int configuredLogLevel()
{
  VoidParameter* p = Configuration::getParam("Log");
  char* v = p ? p->getValueStr() : NULL;
  int level = 30;
  if (v) {
    const char* colon = strrchr(v, ':');
    if (colon && colon[1])
      level = atoi(colon + 1);
    delete[] v;
  }
  return level < 0 ? 0 : level > 100 ? 100 : level;
}

// -RunAsService: log to %ProgramData%\KasmVNC\logs\service.log.
static int serviceMain(const std::vector<std::string>& cli, const char* prog)
{
  std::string error;
  kasmwin::secureDataDir(error);   // reported again once logging is up
  static Logger_File fileLogger("file");
  const std::string logPath = (dataDir() / "logs" / "service.log").string();
  FILE* f = fopen(logPath.c_str(), "a");
  if (f) {
    fileLogger.setFile(f);
    fileLogger.registerLogger();
    LogWriter::setLogParams("*:file:30");
  }
  vlog.info("KasmVNC service starting (built %s %s)", __DATE__, __TIME__);

  kasmwin::events::open();
  kasmwin::ServiceConfig config;
  config.load = [&]() {
    resetServiceParameters();
    kasmwin::SessionMode mode = kasmwin::SessionMode::Console;
    LoadOutcome outcome;
    // Not locked: this process only reads the settings, and reloads them
    // when the policy changes.
    const bool ok = loadConfiguration(cli, prog, mode, outcome, false);
    // The YAML's logging settings (-Log) are for the worker, whose stderr
    // the service sends to kasmvncserver.log. This process keeps its file,
    // at the configured level.
    char logParams[32];
    snprintf(logParams, sizeof(logParams), "*:file:%d", ok ? configuredLogLevel() : 30);
    LogWriter::setLogParams(logParams);
    config.loadError = outcome.error;
    config.policyError = outcome.policyError;
    config.policySummary = outcome.policy.summary();
    config.lockedParameters = joined(outcome.lockedParameters);
    if (!ok)
      return false;
    config.sessionMode = kasmwin::sessionModeName(mode);
    config.virtualDisplay = mode == kasmwin::SessionMode::VirtualDisplay;
    kasmwin::VirtualDisplaySettings v = kasmwin::virtualDisplaySettings();
    config.virtualDisplaySize = v.size;
    config.virtualDisplayGpu = v.gpu;
    config.watchdogMs = v.watchdogMs;
    return true;
  };
  const int rc = kasmwin::runService(config);
  kasmwin::events::close();
  return rc;
}

int main(int argc, char** argv)
{
  kasmwin::installCrashHandler();

  std::vector<std::string> cli(argv + 1, argv + argc);
  for (const std::string& a : cli) {
    if (a == "-h" || a == "-help" || a == "--help") {
      usage(argv[0]);
      return 0;
    }
    if (a == "-version" || a == "--version") {
      fprintf(stderr, "KasmVNC for Windows %s - built %s %s\n",
              KASMVNC_WIN_VERSION_STRING, __DATE__, __TIME__);
      return 0;
    }
  }

  // Service management verbs stand alone.
  if (cli.size() == 1) {
    if (cli[0] == "-InstallService")
      return kasmwin::installService();
    if (cli[0] == "-UninstallService")
      return kasmwin::uninstallService();
    if (cli[0] == "-ConfigureService")
      return kasmwin::configureService();
    if (cli[0] == "-StartService")
      return kasmwin::startService();
    if (cli[0] == "-StopService")
      return kasmwin::stopService();
    if (cli[0] == "-InstallCredentialProvider")
      return kasmwin::sso::installProvider();
    if (cli[0] == "-UninstallCredentialProvider")
      return kasmwin::sso::uninstallProvider();
    if (cli[0] == "-InstallDriver")
      return kasmwin::setup::installDriver(std::wstring());
    if (cli[0] == "-UninstallDriver")
      return kasmwin::setup::uninstallDriver();
    if (cli[0] == "-CreateGroups")
      return kasmwin::setup::createGroups();
    if (cli[0] == "-RemoveGroups")
      return kasmwin::setup::removeGroups();
  }
  if (cli.size() == 2 && cli[0] == "-InstallDriver") {
    std::wstring folder(cli[1].size(), L'\0');
    folder.resize(MultiByteToWideChar(CP_ACP, 0, cli[1].c_str(), (int)cli[1].size(), &folder[0],
                                      (int)folder.size()));
    return kasmwin::setup::installDriver(folder);
  }

  // The service and its worker take no other arguments: their
  // configuration is the YAML in %ProgramData%\KasmVNC, which only
  // Administrators can change.
  kasmwin::WorkerHandles worker;
  if (!cli.empty() && cli[0] == "-RunAsService") {
    if (cli.size() != 1) {
      fprintf(stderr, "-RunAsService takes no other arguments\n");
      return 1;
    }
    runMode = RunMode::Service;
  } else if (!cli.empty() && cli[0] == "-ServiceWorker") {
    if (!kasmwin::parseWorkerHandles(std::vector<std::string>(cli.begin() + 1, cli.end()), worker)) {
      fprintf(stderr, "-ServiceWorker is started by the KasmVNC service only\n");
      return 1;
    }
    runMode = RunMode::Worker;
  }
  if (underService())
    cli.clear();

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    fprintf(stderr, "WSAStartup failed\n");
    return 1;
  }

  setConfigEnvironment();

  if (runMode == RunMode::Service)
    return serviceMain(cli, argv[0]);

  initStdIOLoggers();
  LogWriter::setLogParams("*:stderr:30");

  if (runMode == RunMode::Worker) {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    vlog.info("Service worker %lu starting in session %lu (built %s %s)",
              GetCurrentProcessId(), session, __DATE__, __TIME__);
    // The service signals the stop event when this worker must go.
    HANDLE stop = worker.stop;
    std::thread([stop]() {
      WaitForSingleObject(stop, INFINITE);
      vlog.info("The service asked this worker to stop");
      requestStop();
    }).detach();
  }

  // Connections, authentication and clipboard refusals go to the
  // KasmVNC/Operational event channel (network/audit.h).
  kasmwin::events::open();

  kasmwin::SessionMode sessionMode;
  LoadOutcome loaded;
  const bool loadedOk = loadConfiguration(cli, argv[0], sessionMode, loaded, true);
  // The service already reported this configuration for its worker.
  if (runMode == RunMode::Interactive)
    reportLoad(loaded, loadedOk);
  if (!loadedOk)
    return 1;
  vlog.info("Session mode: %s", kasmwin::sessionModeName(sessionMode));

  // Same checks Xvnc performs at extension init.
  if (!Server::DLP_ClipLog[0] ||
      (strcmp(Server::DLP_ClipLog, "off") &&
       strcmp(Server::DLP_ClipLog, "info") &&
       strcmp(Server::DLP_ClipLog, "verbose"))) {
    vlog.error("Invalid value to %s", Server::DLP_ClipLog.getName());
    return 1;
  }
  unsigned dummyX, dummyY;
  if (sscanf(Server::maxVideoResolution, "%ux%u", &dummyX, &dummyY) != 2 ||
      dummyX < 16 || dummyY < 16) {
    vlog.error("Invalid value to %s", Server::maxVideoResolution.getName());
    return 1;
  }
  if (!watermarkInit()) {
    vlog.error("Invalid watermark params");
    return 1;
  }
  {
    std::string ssoError;
    if (!kasmwin::sso::configure(runMode == RunMode::Worker, sslonly, ssoError)) {
      vlog.error("%s", ssoError.c_str());
      if (runMode == RunMode::Interactive)
        kasmwin::events::configurationError(ssoError);
      return 1;
    }
    if (runMode == RunMode::Worker) {
      kasmwin::sso::setHandoffPipe(worker.handoffOut);
      kasmwin::sso::adoptHandoff(worker.handoffIn);
    }
  }

  // The service restarts its worker whenever the console moves, e.g. after
  // a web Log out signed the user out of Windows: web logouts must outlive
  // the worker, or a revoked token would sign straight back in. The data
  // folder is SYSTEM and Administrators only.
  if (underService())
    kasm_web_logout_persist((dataDir() / "web-logouts.state").string().c_str());

  // websocket.c wakes the main loop through this pipe.
  if (_pipe(wakeuppipe, 256, _O_BINARY) != 0) {
    vlog.error("Cannot create wakeup pipe");
    return 1;
  }

  ensureCertificate();
  checkCertificate();
  ensureVncPasswordFile();
  getPublicIP();

  try {
    std::list<network::SocketListener*> listeners;
    const char* addr = interfaceParam;
    if (!_stricmp(addr, "all"))
      addr = NULL;
    network::createWebsocketListeners(&listeners, websocketPort,
                                      localhostOnly ? "local" : addr,
                                      sslonly, cert, certkey,
                                      disablebasicauth, httpDir);
    vlog.info("Listening for websocket connections on %s interface(s), port %d",
              localhostOnly ? "local" : (const char*)interfaceParam,
              (int)websocketPort);
    kasmwin::events::listening(localhostOnly ? "local" : (const char*)interfaceParam,
                               (uint32_t)(int)websocketPort,
                               sslonly ? "required" : "optional");

    std::vector<std::string_view> codecs;
    const char* codecArg = Server::videoCodec;
    if (codecArg[0]) {
      codecs = SupportedVideoEncoders::parse(codecArg);
      std::erase_if(codecs, [](const auto& c) {
        bool bad = !SupportedVideoEncoders::is_supported(c);
        if (bad)
          vlog.info("Unknown codec %s skipped", std::string(c).c_str());
        return bad;
      });
    }
    const auto& probe = video_encoders::EncoderProbe::get(FFmpeg::get(),
                                                          codecs, nullptr);

    std::string name = (const char*)desktopName;
    if (name.empty()) {
      char host[256] = "windows";
      gethostname(host, sizeof(host));
      name = host;
    }

    kasmwin::WinDesktop desktop(listeners, name.c_str(), outputIndex,
                                sessionMode, probe,
                                runMode == RunMode::Worker);
    if (runMode == RunMode::Worker) {
      // Ctrl+Alt+Del: SendSAS is for services, so the service sends it.
      HANDLE sas = worker.sas;
      desktop.setSasHandler([sas]() { return SetEvent(sas) != FALSE; });
    }
    g_desktop = &desktop;
    SetConsoleCtrlHandler(consoleHandler, TRUE);
    if (g_stop)
      desktop.requestStop();
    desktop.run();
    g_desktop = NULL;
  } catch (rdr::Exception& e) {
    kasmwin::sso::shutdown();
    kasm_internal_cleanup();
    vlog.error("%s", e.str());
    return 1;
  }

  kasmwin::sso::shutdown();
  kasm_internal_cleanup();   // the socket directory in %TEMP%
  kasmwin::events::close();
  WSACleanup();
  return 0;
}

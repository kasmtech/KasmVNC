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

#include <network/TcpSocket.h>
#include <network/iceip.h>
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
#include "Service.h"
#include "WinDesktop.h"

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
                                        "How the desktop is provided: console "
                                        "(share the physical console session), "
                                        "virtual_display (Kasm Virtual Display "
                                        "driver, one monitor per client screen) "
                                        "or multi_session "
                                        "(not implemented yet)",
                                        "console");

extern StringParameter httpDir;

// Launcher options that only mean something to Xvnc on Linux.
static const std::set<std::string> linuxOnly = {
  "geometry", "depth", "fp", "auth", "hw3d", "drinode", "UnixRelay",
  "FreeKeyMappings", "AvoidShiftNumLock", "RawKeyboard", "RemapKeys",
  "SetPrimary", "SendPrimary", "rfbunixpath", "rfbunixmode", "rfbauth",
  "rfbport", "rfbwait", "AllowOverride", "noWebsocket", "QueryConnectTimeout",
};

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
      bool skip = linuxOnly.count(name) != 0;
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

// Loads kasmvnc.yaml layers with the launcher and returns the derived
// arguments. Parameters the user gave on the command line suppress their
// YAML equivalents, as on Linux.
static bool yamlArgs(const std::vector<std::string>& cli,
                     std::vector<std::string>& out)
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
  if (noconfig)
    return true;

  if (!configList.empty()) {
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

    std::set<std::string> supplied;
    for (const std::string& a : cli)
      if (!a.empty() && a[0] == '-')
        supplied.insert(a.substr(0, a.find('=')));
    config.validate(true, true, launcher::cliParameters(cli));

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

    for (const launcher::Argument& a : launcher::arguments(config, ctx, supplied))
      out.push_back(a.value);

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
          "[-SessionMode console|virtual_display] "
          "[-<param> <value> ...]\n"
          "       %s -InstallService | -UninstallService | -StartService | "
          "-StopService\n\n"
          "Without -config, these files are read in order when present:\n"
          "  <install dir>\\kasmvnc_defaults.yaml, kasmvnc_windows.yaml\n"
          "  %%ProgramData%%\\KasmVNC\\kasmvnc.yaml\n"
          "  %%USERPROFILE%%\\.vnc\\kasmvnc.yaml (not for the service)\n\n"
          "The service (run from an elevated prompt) shares the console, "
          "including the\nsign-in screen; its settings, certificate and "
          "logins live in\n%%ProgramData%%\\KasmVNC.\n\n"
          "Parameters:\n", prog, prog);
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

// YAML first, then the command line on top, then the checks the YAML
// validation cannot make. Returns false on a fatal error.
static bool loadConfiguration(const std::vector<std::string>& cli,
                              const char* prog,
                              kasmwin::SessionMode& sessionMode)
{
  std::vector<std::string> fromYaml;
  if (!yamlArgs(cli, fromYaml))
    return false;
  if (!applyArgs(fromYaml, true) || !applyArgs(cli, false)) {
    if (!underService())
      fprintf(stderr, "Run %s -help for the parameter list.\n", prog);
    return false;
  }

  // The command line bypasses the YAML validation, so check the mode here.
  if (!kasmwin::parseSessionMode(sessionModeParam, sessionMode)) {
    vlog.error("Invalid value %s for %s: must be console, virtual_display "
               "or multi_session", (const char*)sessionModeParam,
               sessionModeParam.getName());
    return false;
  }
  if (!kasmwin::sessionModeImplemented(sessionMode)) {
    vlog.error("Session mode %s is not implemented yet; console and "
               "virtual_display are available",
               kasmwin::sessionModeName(sessionMode));
    return false;
  }
  return true;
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

  kasmwin::ServiceConfig config;
  config.load = [&]() {
    kasmwin::SessionMode mode;
    const bool ok = loadConfiguration(cli, prog, mode);
    // The YAML's logging settings (-Log) are for the worker, whose stderr
    // the service sends to kasmvncserver.log. This process keeps its file.
    LogWriter::setLogParams("*:file:30");
    if (!ok)
      return false;
    config.virtualDisplay = mode == kasmwin::SessionMode::VirtualDisplay;
    kasmwin::VirtualDisplaySettings v = kasmwin::virtualDisplaySettings();
    config.virtualDisplaySize = v.size;
    config.virtualDisplayGpu = v.gpu;
    config.watchdogMs = v.watchdogMs;
    return true;
  };
  return kasmwin::runService(config);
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
      fprintf(stderr, "KasmVNC for Windows - built %s %s\n", __DATE__, __TIME__);
      return 0;
    }
  }

  // Service management verbs stand alone.
  if (cli.size() == 1) {
    if (cli[0] == "-InstallService")
      return kasmwin::installService();
    if (cli[0] == "-UninstallService")
      return kasmwin::uninstallService();
    if (cli[0] == "-StartService")
      return kasmwin::startService();
    if (cli[0] == "-StopService")
      return kasmwin::stopService();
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
    if (cli.size() != 3 || !kasmwin::parseWorkerHandles(cli[1].c_str(), cli[2].c_str(), worker)) {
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

  kasmwin::SessionMode sessionMode;
  if (!loadConfiguration(cli, argv[0], sessionMode))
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

  // websocket.c wakes the main loop through this pipe.
  if (_pipe(wakeuppipe, 256, _O_BINARY) != 0) {
    vlog.error("Cannot create wakeup pipe");
    return 1;
  }

  ensureCertificate();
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
    vlog.error("%s", e.str());
    return 1;
  }

  WSACleanup();
  return 0;
}

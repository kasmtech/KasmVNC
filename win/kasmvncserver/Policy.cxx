/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "Policy.h"

#include <ctype.h>
#include <string.h>

namespace kasmwin {

  const char* const policyKey = "SOFTWARE\\Policies\\KasmVNC";

  // 128 MiB: the server's own limit for one clipboard transfer.
  static const uint32_t maxClipboardBytes = 128u * 1024 * 1024;

  const std::vector<PolicyDefinition>& policyDefinitions()
  {
    static const std::vector<PolicyDefinition> defs = {
      // Network and TLS
      {"ListenInterface", PolicyKind::String, "network.interface"},
      {"WebsocketPort", PolicyKind::Number, "network.websocket_port", 1, 65535},
      {"RequireTls", PolicyKind::Boolean, "network.ssl.require_ssl"},
      {"CertificateFile", PolicyKind::String, "network.ssl.pem_certificate"},
      {"CertificateKeyFile", PolicyKind::String, "network.ssl.pem_key"},
      // Session
      {"SessionMode", PolicyKind::String, "windows.session_mode"},
      {"IdleTimeout", PolicyKind::ZeroIsNever, "user_session.idle_timeout", 0, 7 * 86400},
      {"MaxSessionTime", PolicyKind::ZeroIsNever,
       "server.auto_shutdown.active_user_session_timeout", 0, 30 * 86400},
      // Clipboard (data loss prevention)
      {"ClipboardServerToClient", PolicyKind::Boolean,
       "data_loss_prevention.clipboard.server_to_client.enabled"},
      {"ClipboardServerToClientMaxBytes", PolicyKind::ZeroIsUnlimited,
       "data_loss_prevention.clipboard.server_to_client.size", 0, maxClipboardBytes},
      {"ClipboardClientToServer", PolicyKind::Boolean,
       "data_loss_prevention.clipboard.client_to_server.enabled"},
      {"ClipboardClientToServerMaxBytes", PolicyKind::ZeroIsUnlimited,
       "data_loss_prevention.clipboard.client_to_server.size", 0, maxClipboardBytes},
      // Client overrides and encoding
      {"AllowClientOverride", PolicyKind::Boolean,
       "runtime_configuration.allow_client_to_override_kasm_server_settings"},
      {"MaxFrameRate", PolicyKind::Number, "encoding.max_frame_rate", 1, 120},
      // Logging
      {"LogLevel", PolicyKind::Number, "logging.level", 0, 100},
      // Virtual display
      {"VirtualDisplaySize", PolicyKind::String, "windows.virtual_display.size"},
      {"VirtualDisplayGpu", PolicyKind::String, "windows.virtual_display.gpu"},
      // Authentication
      {"DefaultDomain", PolicyKind::String, "security.authentication.os.default_domain"},
    };
    return defs;
  }

  std::string parameterForYamlKey(const std::string& yamlKey)
  {
    for (const auto& option : launcher::options())
      for (const auto& key : option.keys)
        if (key.name == yamlKey)
          return option.name;
    return std::string();
  }

  std::string PolicyResult::summary() const
  {
    std::string out;
    for (const AppliedPolicy& a : applied) {
      if (!out.empty())
        out += ", ";
      out += a.name + "=" + a.value;
    }
    return out;
  }

  namespace {

    const char* typeName(PolicyValue::Type t)
    {
      switch (t) {
      case PolicyValue::Type::String: return "a string";
      case PolicyValue::Type::Dword: return "a DWORD";
      default: return "another registry type";
      }
    }

    // Returns the YAML text for 'v', or sets 'error'.
    std::string convert(const PolicyDefinition& d, const PolicyValue& v, std::string& error)
    {
      const bool wantDword = d.kind != PolicyKind::String;
      const PolicyValue::Type want = wantDword ? PolicyValue::Type::Dword : PolicyValue::Type::String;
      if (v.type != want) {
        error = std::string("must be ") + typeName(want) + ", not " + typeName(v.type);
        return std::string();
      }
      switch (d.kind) {
      case PolicyKind::Boolean:
        if (v.number > 1) {
          error = "must be 0 or 1, not " + std::to_string(v.number);
          return std::string();
        }
        return v.number ? "true" : "false";
      case PolicyKind::Number:
      case PolicyKind::ZeroIsNever:
      case PolicyKind::ZeroIsUnlimited:
        if (v.number < d.min || v.number > d.max) {
          error = "must be " + std::to_string(d.min) + "-" + std::to_string(d.max) +
                  ", not " + std::to_string(v.number);
          return std::string();
        }
        if (v.number == 0 && d.kind == PolicyKind::ZeroIsNever)
          return "never";
        if (v.number == 0 && d.kind == PolicyKind::ZeroIsUnlimited)
          return "unlimited";
        return std::to_string(v.number);
      case PolicyKind::String:
        if (v.text.empty()) {
          error = "is empty";
          return std::string();
        }
        if (v.text.size() > 1024) {
          error = "is longer than 1024 bytes";
          return std::string();
        }
        for (unsigned char c : v.text)
          if (c < 0x20 || c == 0x7f) {
            error = "contains a control character";
            return std::string();
          }
        return v.text;
      }
      error = "has an unknown kind";
      return std::string();
    }
  }

  PolicyResult applyPolicies(const PolicySource& source, launcher::Config& config)
  {
    PolicyResult result;
    for (const PolicyDefinition& d : policyDefinitions()) {
      std::optional<PolicyValue> v = source.read(d.name);
      if (!v)
        continue;
      std::string error;
      std::string text = convert(d, *v, error);
      if (!error.empty()) {
        result.errors.push_back(std::string("Policy ") + d.name + " " + error);
        continue;
      }
      config.set(d.yamlKey, launcher::Node(text));
      // logging.* is one launcher option of three keys, all or none: keep
      // the shared defaults' other two if no YAML layer provided them.
      if (std::string(d.yamlKey) == "logging.level") {
        if (!config.get("logging.log_writer_name").present())
          config.set("logging.log_writer_name", launcher::Node("all"));
        if (!config.get("logging.log_dest").present())
          config.set("logging.log_dest", launcher::Node("logfile"));
      }
      result.applied.push_back({d.name, d.yamlKey, text});
      const std::string param = parameterForYamlKey(d.yamlKey);
      if (!param.empty())
        result.policyParameters.insert(param);
    }
    return result;
  }

  const std::set<std::string>& linuxOnlyOptions()
  {
    static const std::set<std::string> names = {
      "geometry", "depth", "fp", "auth", "hw3d", "drinode", "UnixRelay",
      "FreeKeyMappings", "AvoidShiftNumLock", "RawKeyboard", "RemapKeys",
      "SetPrimary", "SendPrimary", "rfbunixpath", "rfbunixmode", "rfbauth",
      "rfbport", "rfbwait", "AllowOverride", "noWebsocket",
      "IdentityPamService",
    };
    return names;
  }

  bool clientAdjustable(const std::string& parameter)
  {
    // Keep in step with ConnParams::setEncodings(): the Server:: parameters
    // it sets from the client's pseudo-encodings.
    static const char* const names[] = {
      "FrameRate", "JpegVideoQuality", "WebpVideoQuality", "TreatLossless",
      "DynamicQualityMin", "DynamicQualityMax", "VideoArea", "VideoTime",
      "VideoOutTime", "VideoScaling", "GroupOfPicture", "VideoQualityCRFCQP",
    };
    for (const char* n : names) {
      const size_t len = strlen(n);
      if (parameter.size() != len)
        continue;
      size_t i = 0;
      while (i < len && tolower((unsigned char)parameter[i]) == tolower((unsigned char)n[i]))
        i++;
      if (i == len)
        return true;
    }
    return false;
  }

  std::set<std::string> parametersToLock(const std::set<std::string>& policyParameters,
                                         bool clientOverrideAllowed)
  {
    std::set<std::string> out;
    for (const std::string& p : policyParameters)
      if (!clientOverrideAllowed || !clientAdjustable(p))
        out.insert(p);
    return out;
  }

  std::vector<std::string> argumentsFor(const std::vector<launcher::Argument>& args,
                                        const std::set<std::string>& names)
  {
    std::vector<std::string> out;
    bool take = false;
    for (const launcher::Argument& a : args) {
      if (a.kind == launcher::ArgumentKind::OptionName)
        take = a.value.size() > 1 && names.count(a.value.substr(1)) != 0;
      if (take)
        out.push_back(a.value);
    }
    return out;
  }

}

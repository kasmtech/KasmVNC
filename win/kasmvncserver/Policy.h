/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Group Policy for the Windows server.
//
// Administrators set policies with KasmVNC.admx (Group Policy or Intune).
// They land as registry values under HKLM\SOFTWARE\Policies\KasmVNC, and
// each one maps onto an existing kasmvnc.yaml key. The layers are
//
//     policy  >  %ProgramData%\KasmVNC\kasmvnc.yaml (and the command line)
//             >  kasmvnc_windows.yaml  >  kasmvnc_defaults.yaml
//
// Policy values are written into the merged configuration before the YAML
// validation runs, so they are checked by the same rules as YAML. The Xvnc
// parameters they produce win over the YAML and the command line, and are
// then locked (made immutable) against the browser client, with one
// exception: a rendering setting the client may adjust (frame rate,
// quality, ...) stays adjustable while
// runtime_configuration.allow_client_to_override_kasm_server_settings is
// true. The policy then only sets its initial value.
//
// Platform-neutral, so the unit tests can run it on Linux against a fake
// PolicySource. The registry-backed source is in PolicyRegistry.cxx.
//
// Never put a secret in a policy: Group Policy objects in SYSVOL are
// readable by every domain user. No policy here holds a password or a key;
// the certificate policies take file paths.

#ifndef KASMWIN_POLICY_H
#define KASMWIN_POLICY_H

#include <stdint.h>

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../../unix/vncserver-native/config.h"

namespace kasmwin {

  // HKLM\<policyKey>
  extern const char* const policyKey;

  // One registry value, as read.
  struct PolicyValue {
    enum class Type { String, Dword, Other } type = Type::Other;
    std::string text;     // String: UTF-8, already expanded
    uint32_t number = 0;  // Dword
  };

  // Where policy values come from: the registry on Windows, a fake in tests.
  class PolicySource {
  public:
    virtual ~PolicySource() {}
    // nullopt when the value does not exist (the policy is not configured).
    virtual std::optional<PolicyValue> read(const std::string& name) const = 0;
  };

  // How a registry value becomes a YAML value.
  enum class PolicyKind {
    Boolean,       // DWORD 0/1 -> false/true
    Number,        // DWORD in [min, max] -> decimal
    ZeroIsNever,   // DWORD in [min, max], 0 -> "never"
    ZeroIsUnlimited,  // DWORD in [min, max], 0 -> "unlimited"
    String,        // REG_SZ / REG_EXPAND_SZ, non-empty, at most 1024 bytes
  };

  struct PolicyDefinition {
    const char* name;     // registry value name, also the ADMX policy name
    PolicyKind kind;
    const char* yamlKey;  // the kasmvnc.yaml key it sets
    uint32_t min = 0, max = 0;  // for the DWORD kinds
  };

  // Every supported policy, in ADMX order.
  const std::vector<PolicyDefinition>& policyDefinitions();

  struct AppliedPolicy {
    std::string name, yamlKey, value;
  };

  struct PolicyResult {
    std::vector<AppliedPolicy> applied;  // in policyDefinitions() order
    std::vector<std::string> errors;     // one line per invalid value
    // Xvnc parameter names (launcher option names) the applied policies
    // produce. They override the lower layers; parametersToLock() says
    // which of them are also locked against the browser client.
    std::set<std::string> policyParameters;

    bool ok() const { return errors.empty(); }
    // "Name=value, Name=value" for the log; "" when nothing is applied.
    std::string summary() const;
  };

  // Reads every policy from 'source', converts and writes the valid ones
  // into 'config'. Invalid values are reported in errors and not applied;
  // the caller decides (the server refuses to run: a mistyped security
  // policy must not silently fall back to a weaker YAML value). The values
  // still go through Config::validate() afterwards.
  PolicyResult applyPolicies(const PolicySource& source, launcher::Config& config);

  // Launcher options (Xvnc parameters) that only mean something to Xvnc on
  // Linux. The Windows server skips them with a warning instead of
  // rejecting the configuration, and they need no Group Policy decision.
  const std::set<std::string>& linuxOnlyOptions();

  // True for a parameter the browser client may change at run time when
  // client overrides are allowed (the rendering settings ConnParams takes
  // from the client). Case-insensitive.
  bool clientAdjustable(const std::string& parameter);

  // The policy parameters to make immutable: all of them, except the
  // client-adjustable ones while client overrides are allowed, which keep
  // the policy value only as their initial value.
  std::set<std::string> parametersToLock(const std::set<std::string>& policyParameters,
                                         bool clientOverrideAllowed);

  // The launcher option (Xvnc parameter) a YAML key belongs to, or "".
  std::string parameterForYamlKey(const std::string& yamlKey);

  // From launcher::arguments() output: the arguments of the options in
  // 'names' ("-FrameRate", "30", ...), in order.
  std::vector<std::string> argumentsFor(const std::vector<launcher::Argument>& args,
                                        const std::set<std::string>& names);

}

#endif

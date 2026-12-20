# KasmVNC Group Policy

`kasmvncserver.exe` reads machine policy from
`HKLM\SOFTWARE\Policies\KasmVNC`. The administrative template
(`KasmVNC.admx` and `en-US\KasmVNC.adml`) ships in the `policy` folder of the
Windows package. It shows the settings under Computer Configuration >
Administrative Templates > KasmVNC.

## Layering

From strongest to weakest:

1. Group Policy (`HKLM\SOFTWARE\Policies\KasmVNC`)
2. `%ProgramData%\KasmVNC\kasmvnc.yaml` (service), or the YAML layers and
   command line of an interactive server
3. `kasmvnc_windows.yaml` and `kasmvnc_defaults.yaml` next to the executable

Each policy writes one YAML key, and the merged configuration goes through
the same validation as the YAML. A policy value the YAML would reject is
rejected the same way. A policy also beats a command-line option for the same
setting, and `-noconfig` skips the YAML files but never the policy.

**Client overrides.** The browser client can change only the streaming
(rendering) settings: frame rate, image quality, video mode thresholds and
scaling. `AllowClientOverride`
(`runtime_configuration.allow_client_to_override_kasm_server_settings`)
decides whether it may, for policy-set values too:

- **Allowed** (the usual case): a streaming setting set by policy, such as
  `MaxFrameRate`, is the starting value. Each browser can still change it
  from its settings panel, as it can a YAML value.
- **Not allowed** (kiosks and other locked-down deployments): the policy or
  YAML value is enforced. The server log records each refused client value
  as "ignored due to -IgnoreClientSettingsKasm, lacking perms or a locked
  (policy) setting". The browser cannot choose the video encoder either:
  the server streams with the best encoder it found for the configured
  `encoding.video_streaming_mode.codec` that the browser can decode (for
  example NVENC H.264), and uses image mode only when there is none.

Every other server parameter a policy sets (network, TLS, session,
clipboard, logging, virtual display, authentication) is locked for the life of the server.
The browser has no way to change these anyway; the lock also keeps any
other run-time path from changing them.

## Settings

| Policy (registry value) | Type | YAML key | Values |
|---|---|---|---|
| ListenInterface | REG_SZ | `network.interface` | address to listen on, e.g. `0.0.0.0` or `192.0.2.10` |
| WebsocketPort | REG_DWORD | `network.websocket_port` | 1-65535 |
| RequireTls | REG_DWORD | `network.ssl.require_ssl` | 1 TLS only, 0 also plain HTTP |
| CertificateFile | REG_SZ / REG_EXPAND_SZ | `network.ssl.pem_certificate` | PEM file path |
| CertificateKeyFile | REG_SZ / REG_EXPAND_SZ | `network.ssl.pem_key` | PEM key file path |
| SessionMode | REG_SZ | `windows.session_mode` | `auto`, `console` or `virtual_display` |
| IdleTimeout | REG_DWORD | `user_session.idle_timeout` | seconds, 0 never, at most 604800 |
| MaxSessionTime | REG_DWORD | `server.auto_shutdown.active_user_session_timeout` | seconds, 0 never, at most 2592000 |
| ClipboardServerToClient | REG_DWORD | `data_loss_prevention.clipboard.server_to_client.enabled` | 1 allow, 0 block |
| ClipboardServerToClientMaxBytes | REG_DWORD | `data_loss_prevention.clipboard.server_to_client.size` | bytes, 0 unlimited, at most 134217728 |
| ClipboardClientToServer | REG_DWORD | `data_loss_prevention.clipboard.client_to_server.enabled` | 1 allow, 0 block |
| ClipboardClientToServerMaxBytes | REG_DWORD | `data_loss_prevention.clipboard.client_to_server.size` | bytes, 0 unlimited, at most 134217728 |
| AllowClientOverride | REG_DWORD | `runtime_configuration.allow_client_to_override_kasm_server_settings` | 1 allow, 0 deny |
| MaxFrameRate | REG_DWORD | `encoding.max_frame_rate` | 1-120 |
| LogLevel | REG_DWORD | `logging.level` | 0-100, file log verbosity |
| VirtualDisplaySize | REG_SZ | `windows.virtual_display.size` | e.g. `1920x1080` |
| VirtualDisplayGpu | REG_SZ | `windows.virtual_display.gpu` | part of the GPU name (e.g. `NVIDIA`) or an adapter LUID `HHHHHHHH:LLLLLLLL` |
| DefaultDomain | REG_SZ | `security.authentication.os.default_domain` | domain of a user name typed without one, e.g. `CORP` or `corp.example.com`; `.` this computer |

In the editor the certificate is one policy ("TLS certificate files") with both
paths. `RequireTls`, the clipboard switches and `AllowClientOverride` are
Enabled/Disabled policies; the rest take a value.

`MaxSessionTime` ends the server once a client has been connected that long.
Under the service the worker is started again at once, so the effect is that
every client is disconnected and must sign in again.

Not covered by policy, on purpose:

- **Secrets.** Web logins stay in `.kasmpasswd`, and the certificate's
  private key stays in its file. Policy only names file paths. Policy is
  readable by every local user and is copied to every machine in the GPO's
  scope, so it must never hold a password or key.
- **Certificate by thumbprint** from `LocalMachine\My`. Not implemented. A
  non-exportable key there needs CNG signing inside OpenSSL. Use
  `CertificateFile`/`CertificateKeyFile` with a PEM pair, readable only by
  SYSTEM and Administrators.
- **Allowed client networks.** The websocket server has no address filter
  today. Use Windows Firewall rules (which Group Policy can also deploy).

Every other `kasmvnc.yaml` setting has a recorded decision in
[`win/admx/policy-coverage.yaml`](../admx/policy-coverage.yaml): `secret`
(never a policy), `not_applicable` (per-machine detail or tuning) or
`deferred` (a candidate for a future policy, such as watermarks and the
other DLP settings). The unit tests fail if a new setting has no decision.
To add a policy: add it to `policyDefinitions()` in `Policy.cxx`, to
`KasmVNC.admx` and `en-US/KasmVNC.adml`, to the table above, and remove its
line from the coverage file.

## When policy takes effect

**Service: live.** The service watches the policy key
(`RegNotifyChangeKeyValue`). After `gpupdate` or a background refresh it
reloads the configuration once the key has been quiet for 2 s (at most 10 s
after the first change), so a refresh that writes several values, or deletes
the key and writes it again, reloads once. If the effective configuration changed, it logs
event 1005, restarts the worker (clients are disconnected and kasmweb
reconnects), and logs the new values (1003). A Group Policy refresh that
rewrites the same values does nothing. A change to `SessionMode` also logs
2023 and switches between the console and the virtual display.

**Interactive server: at start.** A server started by a user reads policy
once. Restart it to apply a change.

**Invalid values fail closed.** A value of the wrong type or out of range
(for example `MaxFrameRate` = 0, or `SessionMode` as a DWORD) stops the server
from serving: the service logs 1004 with every problem and runs no worker
until the policy is fixed. It picks up the fix by itself. An invalid policy
never falls back to the YAML value, because that could silently undo a
security setting such as a clipboard block. An interactive server prints the
problems and exits. The service also keeps running, without a worker, when
the YAML itself is invalid (1002).

Every applied value is logged to `KasmVNC/Admin` as event 1003, in the form
`MaxFrameRate=30, ClipboardClientToServer=0`, with the locked server
parameters. See [event-log.md](event-log.md).

## Deploying

### Domain Group Policy

Copy `policy\KasmVNC.admx` to `\\<domain>\SYSVOL\<domain>\Policies\PolicyDefinitions\`
and `policy\en-US\KasmVNC.adml` to the `en-US` folder below it (the central
store). For a single machine, copy them to `%WINDIR%\PolicyDefinitions`
instead. Then edit a GPO linked to the computers' OU: Computer Configuration >
Policies > Administrative Templates > KasmVNC. The template is self-contained:
it uses its own namespace (`Kasm.Policies.KasmVNC`) and does not depend on
`Windows.admx`.

### Microsoft Intune

*Not tested against an Intune tenant here. The template follows the rules
for imported ADMX files (machine class only, a key under
`SOFTWARE\Policies`, no dependency on other ADMX files).*

- **Imported administrative templates:** Devices > Configuration > Import
  ADMX. Upload `KasmVNC.admx` with `en-US\KasmVNC.adml`. Then create a profile
  of type Templates > Imported Administrative templates and set the
  KasmVNC settings.
- **OMA-URI ADMX ingestion** (custom profile), for tenants that use it:
  1. Ingest the template, String (XML) with the content of `KasmVNC.admx`:
     `./Device/Vendor/MSFT/Policy/ConfigOperations/ADMXInstall/KasmVNC/Policy/KasmVNC`
  2. Set a policy, for example `MaxFrameRate`:
     `./Device/Vendor/MSFT/Policy/Config/KasmVNC~Policy~KasmVNC~Client/MaxFrameRate`
     with the value `<enabled/><data id="MaxFrameRate" value="30"/>`.
     An Enabled/Disabled policy takes `<enabled/>` or `<disabled/>`.

  The path segment after `Policy~` is the ADMX category path joined with `~`
  (`KasmVNC~Network`, `KasmVNC~Session`, `KasmVNC~Clipboard`, `KasmVNC~Client`,
  `KasmVNC~Logging`, `KasmVNC~VirtualDisplay`). Check these paths in a test
  ring first.

Either way the result is the same registry values, so the server cannot tell
the difference.

### Without the editor

On Windows Home, or for scripted tests, write the values directly from an
elevated prompt. The service applies them at once:

```powershell
reg add HKLM\SOFTWARE\Policies\KasmVNC /v MaxFrameRate /t REG_DWORD /d 30 /f
```

```powershell
reg add HKLM\SOFTWARE\Policies\KasmVNC /v ClipboardClientToServer /t REG_DWORD /d 0 /f
```

Delete a value, or the whole key, to return the setting to the YAML:

```powershell
reg delete HKLM\SOFTWARE\Policies\KasmVNC /f
```

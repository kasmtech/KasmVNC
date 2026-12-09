Name:           kasmvncserver
Version:        1.5.1
Release:        leap15
Summary:        VNC server accessible from a web browser

License: GPL-2.0-or-later
URL: https://github.com/kasmtech/KasmVNC

BuildRequires: rsync
BuildRequires: pkgconfig(libsrtp2)
Requires: xauth, hostname, libxkbcommon-x11-0, xkeyboard-config, x11-tools, openssl, perl, libpixman-1-0, libjpeg8, libgomp1, libXfont2-2, libXdmcp6, libglvnd, xkbcomp, perl-Switch, perl-YAML-Tiny, perl-Hash-Merge-Simple, perl-Scalar-List-Utils, perl-List-MoreUtils, perl-Try-Tiny, perl-DateTime, perl-DateTime-TimeZone, libgbm1, libxshmfence1, at-spi2-core
Conflicts: tigervnc, tigervnc-x11vnc

%description
KasmVNC provides remote web-based access to a Desktop or application.
While VNC is in the name, KasmVNC differs from other VNC variants such
as TigerVNC, RealVNC, and TurboVNC. KasmVNC has broken from the RFB
specification which defines VNC, in order to support modern technologies
and increase security. KasmVNC is accessed by users from any modern
browser and does not support legacy VNC viewer applications. KasmVNC
uses a modern YAML based configuration at the server and user level,
allowing for ease of management. KasmVNC is maintained by Kasm
Technologies Corp, www.kasmweb.com.

%prep

%install
rm -rf $RPM_BUILD_ROOT

TARGET_OS=$KASMVNC_BUILD_OS
TARGET_OS_CODENAME=$KASMVNC_BUILD_OS_CODENAME
TARBALL=$RPM_SOURCE_DIR/kasmvnc.${TARGET_OS}_${TARGET_OS_CODENAME}.tar.gz
TAR_DATA=$(mktemp -d)
tar -xzf "$TARBALL" -C "$TAR_DATA"

SRC=$TAR_DATA/usr/local
SRC_BIN=$SRC/bin
DESTDIR=$RPM_BUILD_ROOT
DST_MAN=$DESTDIR/usr/share/man/man1
# Not a trust-anchor directory (certificates there become system-wide CAs) and not
# /etc/ssl/private (0700 on openSUSE, so unreadable to kasmvnc-cert).
KEY_DIR=/etc/pki/tls/private

mkdir -p $DESTDIR/usr/bin $DESTDIR/usr/share/man/man1 \
  $DESTDIR/usr/share/doc/kasmvncserver $DESTDIR/usr/lib \
  $DESTDIR/%perl_vendorlib $DESTDIR/etc/kasmvnc
cp $SRC_BIN/Xvnc $DESTDIR/usr/bin;
cp $SRC_BIN/vncserver $DESTDIR/usr/bin;
cp -a $SRC_BIN/KasmVNC $DESTDIR/%perl_vendorlib
cp $SRC_BIN/vncconfig $DESTDIR/usr/bin;
cp $SRC_BIN/kasmvncpasswd $DESTDIR/usr/bin;
cp $SRC_BIN/kasmxproxy $DESTDIR/usr/bin;
cp -r $SRC/lib/kasmvnc/ $DESTDIR/usr/lib/kasmvncserver
cp -r $SRC/lib/systemd/ $DESTDIR/usr/lib/
cd $DESTDIR/usr/bin && ln -s kasmvncpasswd vncpasswd;
cp -r $SRC/share/doc/kasmvnc*/* $DESTDIR/usr/share/doc/kasmvncserver/
rsync -r --links --safe-links --exclude '.git*' --exclude po2js --exclude xgettext-html \
  --exclude www/utils/ --exclude .eslintrc --exclude configure \
  $SRC/share/kasmvnc $DESTDIR/usr/share

sed -i -e 's!pem_certificate: .\+$!pem_certificate: '$KEY_DIR'/kasmvnc.pem!' \
    $DESTDIR/usr/share/kasmvnc/kasmvnc_defaults.yaml
sed -i -e 's!pem_key: .\+$!pem_key: '$KEY_DIR'/kasmvnc.pem!' \
    $DESTDIR/usr/share/kasmvnc/kasmvnc_defaults.yaml
sed -e 's/^\([^#]\)/# \1/' $DESTDIR/usr/share/kasmvnc/kasmvnc_defaults.yaml > \
  $DESTDIR/etc/kasmvnc/kasmvnc.yaml
cp $SRC/man/man1/Xvnc.1 $DESTDIR/usr/share/man/man1/;
cp $SRC/share/man/man1/vncserver.1 $DST_MAN;
cp $SRC/share/man/man1/vncconfig.1 $DST_MAN;
cp $SRC/share/man/man1/vncpasswd.1 $DST_MAN;
cp $SRC/share/man/man1/kasmxproxy.1 $DST_MAN;
cd $DST_MAN && ln -s vncpasswd.1 kasmvncpasswd.1;

%preun
stop_vncserver_systemd_services_for_all_logged_in_users() {
  for session in $(list_user_sessions); do
    stop_user_services "$session"
  done
}

list_user_sessions() {
  loginctl list-sessions --no-legend | awk '{print $1}'
}

stop_user_services() {
  local session="$1"

  for service in $(list_active_services); do
    systemctl --user --machine=$(systemd_user_from_session "$session") stop "$service" || true
  done
}

systemd_user_from_session() {
  local session="$1"

  echo $(loginctl show-session "$session" -p Name --value)@
}

list_active_services() {
  systemctl --user --machine=$(systemd_user_from_session "$session") \
    list-units --type=service --state=active --plain --no-legend | \
    awk '{ print $1 }' | grep kasmvncserver
}

stop_vncserver_systemd_services_for_all_logged_in_users

%files
%config(noreplace) /etc/kasmvnc

/usr/bin/*
/usr/lib/kasmvncserver
/usr/lib/systemd/user/kasmvncserver@.service
/usr/share/man/man1/*
%perl_vendorlib/KasmVNC
/usr/share/kasmvnc

%license /usr/share/doc/kasmvncserver/LICENSE.TXT
%doc /usr/share/doc/kasmvncserver/README.md

%changelog
* Mon Jul 27 2026 KasmTech <info@kasm.com> - 1.5.1-leap15
- Fixed Kasm Workspaces sessions failing to recover from unexpected connection drops. The web client now reconnects in place with bounded retries while preserving idle-timeout tracking.
- Fixed excessive server log output in newly generated user configurations by aligning their default log level with KasmVNC defaults.
- Added build and package support for Ubuntu 26.04 (Resolute Raccoon).
* Mon May 25 2026 KasmTech <info@kasmweb.com> - 1.5.0-leap15
- Added video streaming mode with hardware and software accelerated H.264, H.265, and AV1 encoders. Hardware acceleration uses VAAPI (Intel/AMD) and NVENC (NVIDIA).
- Added support for relative mouse input mode for improved UX and application compatibility (e.g. games and apps that require raw mouse deltas).
- Added support for overriding configuration settings via environment variables.
- Optional systemd auto-start integration for deb/rpm packages, with improved upgrade and uninstall handling.
- Added support for Fedora 42 and 43.
- Added support for openSUSE 16.
- Added support for Alpine 3.22 and 3.23.
- Removed support for distro versions that reached end-of-life (Fedora 40 and 41; Alpine 3.18, 3.19, and 3.20).
- FFmpeg 8 compatibility (dropped use of removed avcodec_close API).
- Fixed crash in window manager triggered by null clipboard data during UTF-8 to Latin-1 conversion.
- Fixed bug where closing a secondary monitor would close the entire client connection.
- Fixed Kali Linux image build failures.
- Updated default STUN public IP behavior to avoid undesired external lookups.
- Improved client-side multi-monitor handling with a dedicated reference to the visible canvas.
- Bumped rollup to address security vulnerabilities.
- Updated French translations.
* Fri Apr 24 2026 KasmTech <info@kasmweb.com> - 1.4.2-leap15
- Fixed bug with server-side enforced idle-timeout.
* Mon Dec 01 2025 KasmTech <info@kasmweb.com> - 1.4.1-leap15
- Fixed bug with enforcement of server-side idle-disconnect.
- Added support for graceful disconnect, allowing the client to auto-reconnect on a non-graceful disconnect and not when the server gracefully disconnects.
- Fixed display manager UI to work on touch screens.
* Fri Aug 01 2025 KasmTech <info@kasmweb.com> - 1.4.0-leap15
- Added new API call for retrieving active sessions.
- Added message propagation to clients other users connect or disconnect from the same session.
- Enhanced detection of physical cores vs virtual cores for better tuning of thread counts on multi-threaded processes.
- Significant enhancements of multi-threading performance.
- Upgraded libwebp library to 1.5.0.
- Updated to C++ 20 standard.
- Added network.udp.payload_size to kasm yaml configuration.
- Added build for Debian Trixie.
- Refactor of code to decrease memory usage on client browsers.
- Added support for the Keyboard API for Chromium browsers.
- Added multi-threaded asynchronous decoding of image rects, increasing client side performance.
- Fixed bug with watermark not getting displayed in certain scenarios.
- Fixed bug with case sensitivity of HTTP headers
- Fixed bug with the downloads API not escaping certain characters in returned json.
- Fixed bug causing a segmentation fault on the get_screenshot API handler in certain conditions.
- Bug fixes with multi-monitor, adding and removing displays
- Fix bug with secondary display still showing content after session disconnect in certain scenarios.
- Fixed bug with Ctrl key not working on foreign language keyboards with Chromium based browsers.
- Fix bug with secondary display interaction not counting toward interaction with respect to the idle disconnect setting.
- Fixed memory leak in Firefox.
- Fixed bug with Firefox displaying scrollbars at odd resolutions.
- Fixes to Korean translations.
- Multiple fixes to IME foreign language support.
- Fixed a race condition causing an error message to be displayed erroneously on the client.
* Thu Mar 20 2025 KasmTech <info@kasmweb.com> - 1.3.4-leap15
- Add configuration key network.udp.payload_size.
- Remove support for distro versions that reached end-of-life.
- Add missing dependency on hostname.
- Remove webpack to reduce security vulnerabilities.
- Special characters in filenames are now properly escaped, preventing invalid JSON.
* Fri Oct 25 2024 KasmTech <info@kasmweb.com> - 1.3.3-1
- Allow disabling IP blacklist
- Downloads API for detailed file downloads information
* Tue Sep 24 2024 KasmTech <info@kasmweb.com> - 1.3.2-1
- Disable seamless clipboard on Firefox by default, due to the Firefox overlaying a Paste menu over the canvas.
- Fixed CVE-2024-38449, directory traversal bug in built-in web server.
- Allow for larger header sizes, up to 16k. Provide better logging and handling for requests that contain HTTP headers that are larger than the 16k limit.
- Fixed memory leak in kasmproxy.
- Fixed mime types of downloads to ensure the browser interprets them as downloads.
* Tue Mar 12 2024 KasmTech <info@kasmweb.com> - 1.3.1-1
- Fix exception thrown on Firefox 124 and higher
- Fix artifacts on high resolution secondary screens
- Fixes for touch support on primary and secondary screens
- Fix for Oculus keyboard input
* Mon Feb 05 2024 KasmTech <info@kasmweb.com> - 1.3.0-1
- Multi-monitor support.
- Increased performance with watermark enabled.
- Added support for Fedora 39 and Alpine 319.
- Allow special characters in usernames.
- Better logging of client settings when client connects or changes settings.
- Add support for rotation of text-based watermark.
* Fri Aug 25 2023 KasmTech <info@kasmweb.com> - 1.2.0-leap15
- Add support for Unix relays for bidirectional communication between noVNC
  and containerized applications.
- Text based watermark overlays with date and time support.
- New builds for Bookworm, Alpine 3.18, and Fedora 38.
- Multi-language support.
- Add support for rendering pixmaps via DRI3 GPU acceleration allowing
  compositing and other 3d accelerated workloads in a KasmVNC session.
- Fix crash that can occur.
- Fixed tearing when compositing is enabled with DRI3 hardware acceleration.
- Fix stuck command key on MacOS clients.
* Wed Apr 05 2023 KasmTech <info@kasmweb.com> - 1.1.0-leap15
- Upstream release
* Tue Nov 29 2022 KasmTech <info@kasmweb.com> - 1.0.0-leap15
- WebRTC UDP transit support with support of STUN servers
- Lossless compression using multi-threaded WASM QOI decoder client side
- New yaml based configuration
- Significantly improved FPS through both client-side and server-side improvements.
- Support for the admin to define arbitrary http response headers for the built in web server
- Support for additional mouse buttons
- Refinement of vncserver checks and user prompts
- Added send_full_frame to developer API, forces full frame to be sent to all connected users that have at least read permission.
* Tue Mar 22 2022 KasmTech <info@kasmweb.com> - 0.9.3~beta-1
* Fri Feb 12 2021 KasmTech <info@kasmweb.com> - 0.9.1~beta-1
- Initial release of the rpm package.

%post
  kasmvnc_group="kasmvnc-cert"

  create_kasmvnc_group() {
    if ! getent group "$kasmvnc_group" >/dev/null; then
	    groupadd --system "$kasmvnc_group"
    fi
  }

  # Through 1.5.2 the key and CA:TRUE certificate went into this trust-anchor
  # directory: trusted host-wide and group-readable. Treat the package's key as
  # exposed: delete it, never reuse it, and drop the certificate from the trust
  # store. The functions match builder/portable/migrate-legacy-tls.
  legacy_cert_file=/usr/share/pki/trust/anchors/kasmvnc.pem
  new_cert_file=/etc/pki/tls/private/kasmvnc.pem
  # Set by remove_legacy_trust_anchor: none, package (deleted), moved (copied to
  # admin_cert_file), link (pointed to admin_cert_file), or kept (still in place).
  legacy_outcome=none
  admin_cert_file=

  # Package-manager output is easily lost (unattended updates); keep a journal copy.
  kasmvnc_warn() {
    echo "kasmvncserver: WARNING: $*" >&2
    logger -t kasmvncserver -p user.warning -- "WARNING: $*" >/dev/null 2>&1 || :
  }

  kasmvnc_note() {
    echo "kasmvncserver: $*" >&2
    logger -t kasmvncserver -p user.notice -- "$*" >/dev/null 2>&1 || :
  }

  # Every release generated a self-signed certificate with this subject.
  is_package_certificate() {
    local name=/C=US/ST=VA/L=None/O=None/OU=DoFu/CN=kasm/emailAddress=none@none.none
    [ "$(openssl x509 -in "$1" -noout -subject -nameopt compat 2>/dev/null)" = "subject=$name" ] &&
      [ "$(openssl x509 -in "$1" -noout -issuer -nameopt compat 2>/dev/null)" = "issuer=$name" ]
  }

  # rm -f still fails on an immutable file or a read-only mount.
  remove_legacy_entry() {
    rm -f "$legacy_cert_file" && return 0
    legacy_outcome=kept
    kasmvnc_warn "could not remove $legacy_cert_file, so it is still in the system trust store; remove it and run update-ca-certificates"
    return 1
  }

  remove_legacy_trust_anchor() {
    local backup
    [ -e "$legacy_cert_file" ] || [ -L "$legacy_cert_file" ] || return 0
    if [ -L "$legacy_cert_file" ]; then
      # An admin's link: take it out of the trust store, leave its target alone.
      admin_cert_file=$(readlink -f "$legacy_cert_file" || readlink "$legacy_cert_file")
      remove_legacy_entry || return 0
      legacy_outcome=link
      kasmvnc_warn "removed the symlink $legacy_cert_file (to $admin_cert_file) from the system trust store; $admin_cert_file is unchanged"
    elif is_package_certificate "$legacy_cert_file"; then
      remove_legacy_entry || return 0
      legacy_outcome=package
    else
      # An admin's own certificate and key: keep a root-only copy, don't delete it.
      [ -d /etc/pki/tls ] || install -d -m 755 /etc/pki/tls
      [ -d "${new_cert_file%/*}" ] || install -d -m 755 "${new_cert_file%/*}"
      # mktemp creates it 0600. (No date in the name: rpm expands % in spec scriptlets.)
      if ! backup=$(mktemp "${new_cert_file%/*}/kasmvnc-legacy-XXXXXX") ||
        ! cat "$legacy_cert_file" > "$backup"; then
        rm -f "$backup"
        legacy_outcome=kept
        kasmvnc_warn "could not copy $legacy_cert_file, so it is still in the system trust store; move it out of ${legacy_cert_file%/*} and run update-ca-certificates"
        return 0
      fi
      remove_legacy_entry || { rm -f "$backup"; return 0; }
      legacy_outcome=moved
      admin_cert_file=$backup
      kasmvnc_warn "$legacy_cert_file was not the certificate this package generated; moved it out of the system trust store to $backup (readable by root only)"
    fi
    if ! update-ca-certificates >/dev/null 2>&1; then
      kasmvnc_warn "removed $legacy_cert_file, but update-ca-certificates failed; run it to drop the old KasmVNC certificate from the system trust store"
    fi
  }

  # The shipped defaults named the legacy file, so an admin who uncommented them
  # has exactly that value. Repoint it only when the legacy file was the package's
  # own certificate, whose replacement is equivalent. Anything else (an admin's
  # certificate, a quoted value, a symlinked config) is reported, not edited. So is
  # a config that sets pem_certificate or pem_key to anything but the legacy file,
  # its replacement or no value (empty or ~): repointing half a pair would leave a
  # certificate with a key that is not its own. Only the first YAML document counts,
  # as for the launchers (unix/KasmVNC/Config.pm, unix/vncserver-native/config.cxx);
  # later ones are neither read nor edited.
  migrate_legacy_config() {
    local config=/etc/kasmvnc/kasmvnc.yaml
    local legacy_value new_value line new_line empty_line bom last continued mismatched=0
    [ -f "$config" ] || return 0
    legacy_value=$(echo "$legacy_cert_file" | sed 's/[][\\.*^$+?(){}|,]/\\&/g')
    new_value=$(echo "$new_cert_file" | sed 's/[][\\.*^$+?(){}|,]/\\&/g')
    line="^([[:space:]]*pem_(certificate|key):[[:space:]]+)$legacy_value([[:space:]]+#.*|[[:space:]]*)\$"
    new_line="^([[:space:]]*pem_(certificate|key):[[:space:]]+)$new_value([[:space:]]+#.*|[[:space:]]*)\$"
    empty_line="^[[:space:]]*pem_(certificate|key):([[:space:]]+~)?[[:space:]]*(#.*)?\$"
    # The last line of the first document: the line before the first --- or ... that follows
    # content. Blank lines, comments and directive lines (starting with a percent sign) are not
    # content, and a leading UTF-8 byte-order mark is ignored, as the launchers do.
    bom=$(printf '\357\273\277')
    last=$(sed "1s/^$bom//" "$config" | awk '/^[[:space:]]*$/ || /^[[:space:]]*#/ || /^%/ { next }
      /^(---|\.\.\.)$/ || /^(---|\.\.\.)[[:space:]]/ { if (content) { print NR - 1; done = 1; exit } next }
      { content = 1 }
      END { if (!done) print NR }')
    [ -n "$last" ] || last=$(grep -c '' "$config")
    # An empty pem_certificate or pem_key line is not empty when the next content line is indented
    # deeper, or is a list item at the same indent: the value (or a nested node) sits there.
    continued=$(head -n "$last" "$config" | awk '/^[[:space:]]*$/ || /^[[:space:]]*#/ { next }
      pending { match($0, /^[[:space:]]*/); if (RLENGTH > indent || (RLENGTH == indent && ($0 ~ /^[[:space:]]*-$/ || $0 ~ /^[[:space:]]*-[[:space:]]/))) { print "yes"; exit } pending = 0 }
      /^[[:space:]]*pem_(certificate|key):([[:space:]]+~)?[[:space:]]*(#.*)?$/ { match($0, /^[[:space:]]*/); indent = RLENGTH; pending = 1 }')
    if [ "$legacy_outcome" = package ] && [ ! -L "$config" ] && head -n "$last" "$config" | grep -qE "$line"; then
      if [ -n "$continued" ] || head -n "$last" "$config" | grep -E '^[[:space:]]*pem_(certificate|key):' |
        grep -qvE -e "$line" -e "$new_line" -e "$empty_line"; then
        mismatched=1
      elif sed -i -E "1,${last}s,$line,\\1$new_cert_file\\3," "$config"; then
        kasmvnc_note "updated pem_certificate/pem_key in $config from $legacy_cert_file to $new_cert_file"
      fi
    fi
    head -n "$last" "$config" | grep -v '^[[:space:]]*#' | grep -qF "$legacy_cert_file" || return 0
    if [ "$mismatched" = 1 ]; then
      kasmvnc_warn "$config names $legacy_cert_file, which has been removed, next to a pem_certificate or pem_key that is not a plain reference to it, so nothing was repointed; set both to a matching pair: $new_cert_file for the one this package generates, or your own certificate and key"
      return 0
    fi
    case $legacy_outcome in
      # Still in place, so the config still works; the failure is already reported.
      kept) ;;
      moved) kasmvnc_warn "$config still names $legacy_cert_file, which was moved to $admin_cert_file (root only); point pem_certificate and pem_key at your certificate, or at $new_cert_file for the one this package generates" ;;
      link) kasmvnc_warn "$config still names $legacy_cert_file, a symlink that has been removed; point pem_certificate and pem_key at its target, $admin_cert_file" ;;
      *) kasmvnc_warn "$config still names $legacy_cert_file, which has been removed; point pem_certificate and pem_key at $new_cert_file" ;;
    esac
  }

  make_self_signed_certificate() {
    local cert_dir=/etc/pki/tls/private
    local cert_file="$cert_dir/kasmvnc.pem"
    local dir
    [ -f "$cert_file" ] && return 0

    # Not shipped by openSUSE; kasmvnc-cert members must be able to traverse them.
    [ -d /etc/pki/tls ] || install -d -m 755 /etc/pki/tls
    [ -d "$cert_dir" ] || install -d -m 755 "$cert_dir"
    # An existing directory may block them; report it rather than loosen a key directory.
    for dir in /etc/pki /etc/pki/tls "$cert_dir"; do
      case $(stat -c %A "$dir") in
        *[xt]) ;;
        *) kasmvnc_warn "$dir is not searchable by other users, so kasmvnc-cert members may be unable to read $cert_file" ;;
      esac
    done

    # The package owns this request config: the host's openssl.cnf may lack v3_req or
    # set other extensions, and -addext adds a second basicConstraints on OpenSSL 1.1.1.
    local request_config
    request_config=$(mktemp "$cert_file.XXXXXX") || return 1
    printf '[req]\ndistinguished_name = dn\nx509_extensions = ext\n[dn]\n[ext]\nbasicConstraints = CA:FALSE\n' > "$request_config"
    openssl req -config "$request_config" -x509 -nodes -days 3650 -newkey rsa:2048 \
      -keyout "$cert_file" \
      -out "$cert_file" -subj \
      "/C=US/ST=VA/L=None/O=None/OU=DoFu/CN=kasm/emailAddress=none@none.none"
    rm -f "$request_config"
    chgrp "$kasmvnc_group" "$cert_file"
    chmod 640 "$cert_file"
  }

  create_kasmvnc_group
  remove_legacy_trust_anchor
  migrate_legacy_config
  make_self_signed_certificate

%postun
  is_uninstall=0

  if [ "$1" == 0 ]; then
    is_uninstall=1
  fi
  if [ "$is_uninstall" = 1 ]; then
    rm -f /etc/pki/tls/private/kasmvnc.pem
  fi

#!/bin/bash
set -eu

scripts="$(dirname "$0")"
CROSSDESK_INSTALL_APP_BUNDLE=RustDesk.app "$scripts/autostart_postinstall.sh" "$@"

# Keep the previous bundle outside Applications for rollback after replacement.
# The app, settings, and launch agent share the original CrossDesk identity.
target="${3%/}"
legacy="$target${2%/}/CrossDesk.app"
installed="$target${2%/}/RustDesk.app"
if [[ ! -d "$legacy" || -L "$legacy" || ! -x "$installed/Contents/MacOS/CrossDesk" ]]; then
    exit 0
fi
legacy_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \
    "$legacy/Contents/Info.plist" 2>/dev/null || true)"
case "$legacy_id" in
    cn.crossdesk.app|cn.crossdesk.CrossDesk|com.crossdesk.app|com.crossdesk.CrossDesk|com.kunkundi.crossdesk|com.kunkundi.CrossDesk) ;;
    *) exit 0 ;;
esac

# A failed backup must leave the previous app intact.
support="$target/Library/Application Support/CrossDesk"
if [[ -L "$support" ]] || ! /bin/mkdir -p "$support" ||
   [[ "$(/usr/bin/stat -f '%u:%Sp' "$support")" != 0:drwxr-xr-x ]]; then
    echo "The previous CrossDesk.app was kept in Applications." >&2
    exit 0
fi
if backup="$(/usr/bin/mktemp -d "$support/PreviousApp.XXXXXX")"; then
    /bin/mv -- "$legacy" "$backup/" || echo "The previous CrossDesk.app was kept in Applications." >&2
fi
exit 0

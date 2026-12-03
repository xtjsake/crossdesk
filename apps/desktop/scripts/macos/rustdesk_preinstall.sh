#!/bin/bash
set -eu

destination="${3%/}${2%/}/RustDesk.app"
if [[ -e "$destination" || -L "$destination" ]]; then
    if [[ -L "$destination" || ! -d "$destination" ]] ||
       [[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \
          "$destination/Contents/Info.plist" 2>/dev/null || true)" != cn.crossdesk.app ]]; then
        echo "RustDesk.app is already installed at this destination. Move that application before installing this CrossDesk build." >&2
        exit 1
    fi
fi

migration="$(dirname "$0")/tcc_migration_preinstall.sh"
if [[ -x "$migration" ]]; then
    CROSSDESK_INSTALL_APP_BUNDLE=RustDesk.app "$migration" "$@"
fi

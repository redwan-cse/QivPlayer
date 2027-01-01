#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Opt-in developer provisioning for com.qivplayer.qivroot (runs in qiv_dev_root_provision domain).
# Enables .Launcher strictly on foreground unlocked non-headless owner user 0 when installed at
# the exact regular /product/app/QivRoot/QivRoot.apk path; disables it on all other users/profiles.

PKG="com.qivplayer.qivroot"
ALIAS="${PKG}/${PKG}.Launcher"
EXPECTED_PRODUCT="/product/app/QivRoot/QivRoot.apk"
EXPECTED_SYS_PRODUCT="/system/product/app/QivRoot/QivRoot.apk"

disable_all_users() {
    USERS_OUT="$(/system/bin/cmd user list 2>/dev/null || /system/bin/pm list users 2>/dev/null || true)"
    printf '%s\n' "$USERS_OUT" | while IFS= read -r line; do
        uid="${line#*UserInfo\{}"
        if [ "$uid" = "$line" ]; then
            continue
        fi
        uid="${uid%%:*}"
        case "$uid" in
            ''|*[!0-9]*) continue ;;
        esac
        /system/bin/cmd package disable --user "$uid" "$ALIAS" >/dev/null 2>&1 || true
    done
}

# Verify exact owner-user-0 package path and reject symlinks or updated/sideloaded paths.
PM_PATH="$(/system/bin/cmd package path --user 0 "$PKG" 2>/dev/null || true)"
APK_FILE=""
if [ "$PM_PATH" = "package:${EXPECTED_PRODUCT}" ] && [ -f "$EXPECTED_PRODUCT" ] && [ ! -L "$EXPECTED_PRODUCT" ]; then
    APK_FILE="$EXPECTED_PRODUCT"
elif [ "$PM_PATH" = "package:${EXPECTED_SYS_PRODUCT}" ] && [ -f "$EXPECTED_SYS_PRODUCT" ] && [ ! -L "$EXPECTED_SYS_PRODUCT" ]; then
    APK_FILE="$EXPECTED_SYS_PRODUCT"
else
    disable_all_users
    exit 0
fi

# Never enable on headless system user mode.
HEADLESS="$(/system/bin/getprop ro.fw.mu.headless_system_user 2>/dev/null || true)"
if [ "$HEADLESS" = "true" ] || [ "$HEADLESS" = "1" ]; then
    disable_all_users
    exit 0
fi

# Wait briefly for owner user 0 to reach foreground state on cold boot.
OWNER_FG=0
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    CUR_USER="$(/system/bin/cmd activity get-current-user 2>/dev/null || true)"
    if [ "$CUR_USER" = "0" ]; then
        OWNER_FG=1
        break
    fi
    sleep 1
done

# Inspect user list: enable strictly on non-profile owner user 0; disable on every other user/profile.
USER_LINES="$(/system/bin/cmd user list 2>/dev/null || /system/bin/pm list users 2>/dev/null || true)"
OWNER_OK=0
printf '%s\n' "$USER_LINES" | while IFS= read -r line; do
    uid="${line#*UserInfo\{}"
    if [ "$uid" = "$line" ]; then
        continue
    fi
    uid="${uid%%:*}"
    case "$uid" in
        ''|*[!0-9]*) continue ;;
    esac
    if [ "$uid" != "0" ]; then
        /system/bin/cmd package disable --user "$uid" "$ALIAS" >/dev/null 2>&1 || true
    fi
done

if [ "$OWNER_FG" -eq 1 ] && [ -n "$APK_FILE" ]; then
    OWNER_LINE="$(printf '%s\n' "$USER_LINES" | /system/bin/grep 'UserInfo{0:' | /system/bin/head -n1 || true)"
    case "$OWNER_LINE" in
        *running*)
            case "$OWNER_LINE" in
                *PROFILE*|*profile*) OWNER_OK=0 ;;
                *) OWNER_OK=1 ;;
            esac
            ;;
        *) OWNER_OK=0 ;;
    esac
fi

if [ "$OWNER_OK" -eq 1 ]; then
    /system/bin/cmd package enable --user 0 "$ALIAS" >/dev/null 2>&1 || true
else
    /system/bin/cmd package disable --user 0 "$ALIAS" >/dev/null 2>&1 || true
fi

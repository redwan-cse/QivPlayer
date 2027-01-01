#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Opt-in developer provisioning for com.qivplayer.qivroot (runs in qiv_dev_root_provision domain).
# Enables .Launcher strictly on foreground unlocked non-headless non-profile owner user 0 when
# installed at the exact regular /product/app/QivRoot/QivRoot.apk path; disables it on all other
# users/profiles and whenever owner user 0 is locked, backgrounded, headless, or profile-flagged.

PKG="com.qivplayer.qivroot"
ALIAS="${PKG}/${PKG}.Launcher"
EXPECTED_PRODUCT="/product/app/QivRoot/QivRoot.apk"
EXPECTED_SYS_PRODUCT="/system/product/app/QivRoot/QivRoot.apk"

# UserInfo flags (android.content.pm.UserInfo):
# FLAG_FULL=0x0400, FLAG_SYSTEM=0x0800, FLAG_PROFILE=0x1000.
FLAG_FULL=1024
FLAG_SYSTEM=2048
FLAG_PROFILE=4096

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

disable_nonzero_users() {
    USERS_OUT="$1"
    printf '%s\n' "$USERS_OUT" | while IFS= read -r line; do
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

# Wait briefly for owner user 0 to reach foreground, CE-available, and RUNNING_UNLOCKED state
# with valid non-profile SYSTEM|FULL flags and type (never using arbitrary display names).
# Uses an anonymous pipe (no here-doc) so mksh never attempts to create a temp file in this domain.
# Also re-triggered by init on property:sys.boot_completed=1 && property:sys.user.0.ce_available=true.
user0_unlocked_owner_eligible() {
    DUMP_TEXT="$1"
    printf '%s\n' "$DUMP_TEXT" | {
        IN_U0=0
        U0_FLAGS_HEX=""
        U0_TYPE=""
        U0_STATE=""
        while IFS= read -r line; do
            case "$line" in
                *'UserInfo{0:'*)
                    IN_U0=1
                    rest="${line#*UserInfo\{0:}"
                    # Extract final ':'-separated field before '}' so display names containing ':' are safe.
                    tail_part="${rest%%\}*}"
                    U0_FLAGS_HEX="${tail_part##*:}"
                    continue
                    ;;
                *'UserInfo{'*)
                    if [ "$IN_U0" -eq 1 ]; then
                        break
                    fi
                    continue
                    ;;
            esac
            if [ "$IN_U0" -eq 1 ]; then
                case "$line" in
                    '    Type: '*)
                        if [ -z "$U0_TYPE" ]; then
                            U0_TYPE="${line#*Type: }"
                            U0_TYPE="${U0_TYPE%% *}"
                        fi
                        ;;
                    '    State: '*)
                        if [ -z "$U0_STATE" ]; then
                            U0_STATE="${line#*State: }"
                            U0_STATE="${U0_STATE%% *}"
                        fi
                        ;;
                esac
            fi
        done

        case "$U0_FLAGS_HEX" in
            ''|*[!0-9a-fA-F]*) echo "DENY"; return 0 ;;
        esac

        if [ "$IN_U0" -eq 1 ] &&
           [ "$U0_TYPE" = "android.os.usertype.full.SYSTEM" ] &&
           [ "$U0_STATE" = "RUNNING_UNLOCKED" ]; then
            U0_FLAGS_VAL=$((0x$U0_FLAGS_HEX))
            if [ $((U0_FLAGS_VAL & FLAG_PROFILE)) -eq 0 ] &&
               [ $((U0_FLAGS_VAL & FLAG_SYSTEM)) -ne 0 ] &&
               [ $((U0_FLAGS_VAL & FLAG_FULL)) -ne 0 ]; then
                echo "ALLOW"
                return 0
            fi
        fi
        echo "DENY"
    }
}

USER_LINES="$(/system/bin/cmd user list 2>/dev/null || /system/bin/pm list users 2>/dev/null || true)"
disable_nonzero_users "$USER_LINES"

OWNER_OK=0
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    CUR_USER="$(/system/bin/cmd activity get-current-user 2>/dev/null || true)"
    CE_AVAIL="$(/system/bin/getprop sys.user.0.ce_available 2>/dev/null || true)"
    if [ "$CUR_USER" = "0" ] && [ "$CE_AVAIL" = "true" ]; then
        DUMP_USER="$(/system/bin/dumpsys user 2>/dev/null || true)"
        if [ "$(user0_unlocked_owner_eligible "$DUMP_USER")" = "ALLOW" ]; then
            OWNER_OK=1
            break
        fi
    fi
    sleep 1
done

if [ "$OWNER_OK" -eq 1 ] && [ -n "$APK_FILE" ]; then
    /system/bin/cmd package enable --user 0 "$ALIAS" >/dev/null 2>&1 || true
else
    /system/bin/cmd package disable --user 0 "$ALIAS" >/dev/null 2>&1 || true
fi

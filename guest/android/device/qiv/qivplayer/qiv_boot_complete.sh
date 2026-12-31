#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Post-boot consumer setup for QivPlayer Android 16 (runs in dedicated qiv_boot_setup domain).

/system/bin/cmd settings put global stay_on_while_plugged_in 7
/system/bin/cmd settings put system screen_off_timeout 2147483647
/system/bin/cmd settings put secure screensaver_enabled 0
/system/bin/cmd settings put secure doze_enabled 0
/system/bin/cmd power wakeup 2>/dev/null || true
/system/bin/cmd window dismiss-keyguard 2>/dev/null || true
# Phase 7B.7: lock upright display orientation so portrait/fullscreen apps never render 90 deg sideways on PC monitors.
/system/bin/cmd window fixed-to-user-rotation enabled 2>/dev/null || true
/system/bin/cmd window user-rotation lock 0 2>/dev/null || true
/system/bin/cmd window set-ignore-orientation-request true 2>/dev/null || true

DEVNAME="$(/system/bin/getprop ro.boot.qiv_device_name)"
if [ -n "$DEVNAME" ]; then
    DEVNAME="$(printf '%s' "$DEVNAME" | /system/bin/tr '~' ' ')"
    /system/bin/cmd settings put global device_name "$DEVNAME"
fi

# Clear stale cached wm size/density overrides when host resolution/orientation changed (e.g. Rotate).
QIV_W="$(/system/bin/getprop ro.boot.qiv_width)"
QIV_H="$(/system/bin/getprop ro.boot.qiv_height)"
QIV_DPI="$(/system/bin/getprop ro.boot.qiv_dpi)"
if [ -n "$QIV_W" ] && [ -n "$QIV_H" ] && [ -n "$QIV_DPI" ]; then
    CUR_DISP="${QIV_W}x${QIV_H}@${QIV_DPI}"
    PREV_DISP="$(/system/bin/cmd settings get global qiv_last_display 2>/dev/null || true)"
    if [ "$PREV_DISP" != "$CUR_DISP" ]; then
        /system/bin/cmd window size reset 2>/dev/null || true
        /system/bin/cmd window density reset 2>/dev/null || true
        /system/bin/cmd settings put global qiv_last_display "$CUR_DISP" 2>/dev/null || true
    fi
fi

NETMODE="$(/system/bin/getprop ro.boot.qiv_net_mode)"
if [ "$NETMODE" != "eth" ] && [ "$NETMODE" != "ethernet" ] && [ -d /sys/class/net/wlan0 ]; then
    SSID=""
    if [ -r /sys/module/virt_wifi/parameters/ssid ]; then
        read -r SSID < /sys/module/virt_wifi/parameters/ssid || SSID=""
    fi
    if [ -z "$SSID" ]; then
        SSID="VirtWifi"
    fi
    /system/bin/cmd wifi set-wifi-enabled enabled
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if /system/bin/cmd wifi status 2>/dev/null | grep -q "Wifi is enabled"; then
            break
        fi
        sleep 1
    done
    /system/bin/cmd wifi start-scan 2>/dev/null || true
    sleep 2
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if /system/bin/cmd wifi connect-network "$SSID" open 2>/dev/null; then
            break
        fi
        sleep 1
    done
fi

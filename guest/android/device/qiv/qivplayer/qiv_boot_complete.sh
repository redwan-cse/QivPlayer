#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Post-boot consumer setup for QivPlayer Android 16 (runs in dedicated qiv_boot_setup domain).

/system/bin/cmd settings put system screen_off_timeout 2147483647
/system/bin/cmd battery set ac 1
/system/bin/cmd battery set level 100
/system/bin/cmd battery set status 5
/system/bin/cmd battery set present 1

DEVNAME="$(/system/bin/getprop ro.boot.qiv_device_name)"
if [ -n "$DEVNAME" ]; then
    /system/bin/cmd settings put global device_name "$DEVNAME"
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

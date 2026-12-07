#!/system/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Post-boot consumer setup for QivPlayer Android 16.

settings put system screen_off_timeout 2147483647
cmd battery set ac 1
cmd battery set level 100
cmd battery set status 5
cmd battery set present 1

DEVNAME="$(getprop ro.boot.qiv_device_name)"
if [ -n "$DEVNAME" ]; then
    settings put global device_name "$DEVNAME"
    setprop net.hostname "$DEVNAME"
fi

NETMODE="$(getprop ro.boot.qiv_net_mode)"
if [ "$NETMODE" = "eth" ] || [ "$NETMODE" = "ethernet" ]; then
    ifconfig eth0 up 2>/dev/null || true
elif [ -d /sys/class/net/wlan0 ]; then
    SSID=""
    if [ -r /sys/module/virt_wifi/parameters/ssid ]; then
        read -r SSID < /sys/module/virt_wifi/parameters/ssid || SSID=""
    fi
    if [ -z "$SSID" ]; then
        SSID="VirtWifi"
    fi
    cmd wifi set-wifi-enabled enabled
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if cmd wifi status 2>/dev/null | grep -q "Wifi is enabled"; then
            break
        fi
        sleep 1
    done
    cmd wifi start-scan 2>/dev/null || true
    sleep 2
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if cmd wifi connect-network "$SSID" open 2>/dev/null; then
            break
        fi
        sleep 1
    done
fi

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure Linux NETLINK_ROUTE helper wrapping eth0 (qiv_net) into virt_wifi wlan0.
// Zero Cuttlefish library dependency. Respects ro.boot.qiv_net_mode=eth fallback.
#define LOG_TAG "qiv_setup_wifi"

#include <cutils/properties.h>
#include <log/log.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

void add_rtattr(nlmsghdr* nlh, size_t max_len, uint16_t type, const void* data, size_t len) {
    const size_t aligned_len = RTA_LENGTH(len);
    if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(aligned_len) > max_len) {
        return;
    }
    auto* rta = reinterpret_cast<rtattr*>(
        reinterpret_cast<char*>(nlh) + NLMSG_ALIGN(nlh->nlmsg_len));
    rta->rta_type = type;
    rta->rta_len = static_cast<uint16_t>(aligned_len);
    if (len > 0u && data != nullptr) {
        std::memcpy(RTA_DATA(rta), data, len);
    }
    nlh->nlmsg_len = static_cast<uint32_t>(
        NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(aligned_len));
}

rtattr* begin_nested_rtattr(nlmsghdr* nlh, size_t max_len, uint16_t type) {
    if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(RTA_LENGTH(0)) > max_len) {
        return nullptr;
    }
    auto* nest = reinterpret_cast<rtattr*>(
        reinterpret_cast<char*>(nlh) + NLMSG_ALIGN(nlh->nlmsg_len));
    add_rtattr(nlh, max_len, type, nullptr, 0u);
    return nest;
}

void end_nested_rtattr(nlmsghdr* nlh, rtattr* nest) {
    if (nest == nullptr) {
        return;
    }
    nest->rta_len = static_cast<uint16_t>(
        reinterpret_cast<char*>(nlh) + nlh->nlmsg_len - reinterpret_cast<char*>(nest));
}

int send_rtnl_request(int nl_fd, nlmsghdr* nlh) {
    sockaddr_nl dst{};
    dst.nl_family = AF_NETLINK;
    if (sendto(nl_fd, nlh, nlh->nlmsg_len, 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) < 0) {
        return -errno;
    }
    alignas(4) char rsp[1024]{};
    const ssize_t n = recv(nl_fd, rsp, sizeof(rsp), 0);
    if (n < 0) {
        return -errno;
    }
    const auto* rh = reinterpret_cast<const nlmsghdr*>(rsp);
    if (static_cast<size_t>(n) >= NLMSG_LENGTH(sizeof(nlmsgerr)) &&
        rh->nlmsg_len >= NLMSG_LENGTH(sizeof(nlmsgerr)) &&
        rh->nlmsg_type == NLMSG_ERROR) {
        const auto* err = reinterpret_cast<const nlmsgerr*>(NLMSG_DATA(rh));
        return err->error;
    }
    return 0;
}

int set_iface_up(const char* name, bool up) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -errno;
    }
    ifreq ifr{};
    std::strncpy(ifr.ifr_name, name, IFNAMSIZ - 1u);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
        const int err = -errno;
        close(fd);
        return err;
    }
    if (up) {
        ifr.ifr_flags |= IFF_UP;
    } else {
        ifr.ifr_flags &= ~IFF_UP;
    }
    const int rc = (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) ? -errno : 0;
    close(fd);
    return rc;
}

int rename_iface(int nl_fd, unsigned int ifindex, const char* new_name) {
    alignas(4) char buf[512]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    nlh->nlmsg_type = RTM_SETLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    nlh->nlmsg_seq = 1u;

    auto* ifi = reinterpret_cast<ifinfomsg*>(NLMSG_DATA(nlh));
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = static_cast<int>(ifindex);
    add_rtattr(nlh, sizeof(buf), IFLA_IFNAME, new_name, std::strlen(new_name) + 1u);
    return send_rtnl_request(nl_fd, nlh);
}

int create_virt_wifi_iface(int nl_fd, unsigned int lower_ifindex, const char* upper_name) {
    alignas(4) char buf[512]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    nlh->nlmsg_type = RTM_NEWLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
    nlh->nlmsg_seq = 2u;

    auto* ifi = reinterpret_cast<ifinfomsg*>(NLMSG_DATA(nlh));
    ifi->ifi_family = AF_UNSPEC;

    const uint32_t link_idx = static_cast<uint32_t>(lower_ifindex);
    add_rtattr(nlh, sizeof(buf), IFLA_LINK, &link_idx, sizeof(link_idx));
    add_rtattr(nlh, sizeof(buf), IFLA_IFNAME, upper_name, std::strlen(upper_name) + 1u);

    rtattr* linkinfo = begin_nested_rtattr(nlh, sizeof(buf), IFLA_LINKINFO);
    static constexpr char kKind[] = "virt_wifi";
    add_rtattr(nlh, sizeof(buf), IFLA_INFO_KIND, kKind, sizeof(kKind) - 1u);
    end_nested_rtattr(nlh, linkinfo);

    return send_rtnl_request(nl_fd, nlh);
}

} // namespace

int main() {
    char net_mode[PROPERTY_VALUE_MAX]{};
    property_get("ro.boot.qiv_net_mode", net_mode, "wifi");
    if (std::strcmp(net_mode, "eth") == 0 || std::strcmp(net_mode, "ethernet") == 0) {
        ALOGI("ro.boot.qiv_net_mode=%s: leaving eth0 in direct Ethernet mode", net_mode);
        return 0;
    }

    if (if_nametoindex("wlan0") != 0u) {
        ALOGI("wlan0 already exists; ensuring buried_eth0 is UP");
        (void)set_iface_up("buried_eth0", true);
        return 0;
    }

    const int nl_fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (nl_fd < 0) {
        ALOGE("Failed creating NETLINK_ROUTE socket: %s", std::strerror(errno));
        return 1;
    }
    sockaddr_nl local{};
    local.nl_family = AF_NETLINK;
    if (bind(nl_fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0) {
        ALOGE("Failed binding NETLINK_ROUTE socket: %s", std::strerror(errno));
        close(nl_fd);
        return 1;
    }

    unsigned int lower_idx = if_nametoindex("buried_eth0");
    if (lower_idx == 0u) {
        const unsigned int eth0_idx = if_nametoindex("eth0");
        if (eth0_idx == 0u) {
            ALOGE("Neither eth0 nor buried_eth0 found; cannot attach virt_wifi wlan0");
            close(nl_fd);
            return 1;
        }
        (void)set_iface_up("eth0", false);
        const int rrc = rename_iface(nl_fd, eth0_idx, "buried_eth0");
        if (rrc != 0) {
            ALOGE("Failed renaming eth0 -> buried_eth0: err=%d", rrc);
            close(nl_fd);
            return 1;
        }
        lower_idx = if_nametoindex("buried_eth0");
    }

    const int crc = create_virt_wifi_iface(nl_fd, lower_idx, "wlan0");
    close(nl_fd);
    if (crc != 0 && crc != -EEXIST) {
        ALOGE("Failed creating virt_wifi wlan0 over buried_eth0: err=%d", crc);
        return 1;
    }

    if (const int urc = set_iface_up("buried_eth0", true); urc != 0) {
        ALOGE("Failed bringing buried_eth0 UP: err=%d", urc);
        return 1;
    }

    ALOGI("Successfully created virt_wifi wlan0 wrapping buried_eth0 (qiv_net)");
    return 0;
}

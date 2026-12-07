// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal static nl80211 station connect utility for QivPlayer Linux 6.1 virt_wifi tests.
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void nla_put(struct nlmsghdr *nlh, size_t max_len, uint16_t type,
                    const void *data, size_t len) {
    struct nlattr *nla = (struct nlattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
    size_t aligned = NLA_ALIGN(NLA_HDRLEN + len);
    if (NLMSG_ALIGN(nlh->nlmsg_len) + aligned > max_len) {
        return;
    }
    nla->nla_type = type;
    nla->nla_len = (uint16_t)(NLA_HDRLEN + len);
    if (len > 0 && data != NULL) {
        memcpy((char *)nla + NLA_HDRLEN, data, len);
    }
    nlh->nlmsg_len = (uint32_t)(NLMSG_ALIGN(nlh->nlmsg_len) + aligned);
}

static int resolve_nl80211_family(int fd) {
    unsigned char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(struct genlmsghdr));
    nlh->nlmsg_type = GENL_ID_CTRL;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    nlh->nlmsg_seq = 1;
    struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
    gh->cmd = CTRL_CMD_GETFAMILY;
    gh->version = 1;
    const char *name = "nl80211";
    nla_put(nlh, sizeof(buf), CTRL_ATTR_FAMILY_NAME, name, strlen(name) + 1);

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (sendto(fd, buf, nlh->nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        return -1;
    }

    int family_id = -1;
    for (;;) {
        unsigned char rbuf[4096];
        ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
        if (n <= 0) {
            break;
        }
        for (struct nlmsghdr *h = (struct nlmsghdr *)rbuf; NLMSG_OK(h, (unsigned int)n);
             h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(h);
                if (err->error == 0) {
                    return family_id;
                }
                return -1;
            }
            if (h->nlmsg_type == GENL_ID_CTRL) {
                size_t hdr_len = NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(struct genlmsghdr));
                struct nlattr *a = (struct nlattr *)((char *)h + hdr_len);
                int rem = (int)(h->nlmsg_len - hdr_len);
                while (rem >= (int)NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= rem) {
                    if (a->nla_type == CTRL_ATTR_FAMILY_ID && a->nla_len >= NLA_HDRLEN + 2) {
                        uint16_t fid = 0;
                        memcpy(&fid, (char *)a + NLA_HDRLEN, 2);
                        family_id = (int)fid;
                    }
                    int step = (int)NLA_ALIGN(a->nla_len);
                    rem -= step;
                    a = (struct nlattr *)((char *)a + step);
                }
            }
        }
    }
    return family_id;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <ifname> <ssid>\n", argv[0]);
        return 2;
    }
    unsigned int ifindex = if_nametoindex(argv[1]);
    if (ifindex == 0) {
        perror("if_nametoindex");
        return 1;
    }
    const char *ssid = argv[2];
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > 32) {
        fprintf(stderr, "Invalid SSID length\n");
        return 2;
    }

    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
    if (fd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_nl local;
    memset(&local, 0, sizeof(local));
    local.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        perror("bind");
        close(fd);
        return 1;
    }

    int family = resolve_nl80211_family(fd);
    if (family < 0) {
        fprintf(stderr, "Failed resolving nl80211 family\n");
        close(fd);
        return 1;
    }

    unsigned char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(struct genlmsghdr));
    nlh->nlmsg_type = (uint16_t)family;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    nlh->nlmsg_seq = 2;
    struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
    gh->cmd = NL80211_CMD_CONNECT;
    gh->version = 1;

    uint32_t idx32 = (uint32_t)ifindex;
    nla_put(nlh, sizeof(buf), NL80211_ATTR_IFINDEX, &idx32, sizeof(idx32));
    nla_put(nlh, sizeof(buf), NL80211_ATTR_SSID, ssid, ssid_len);

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (sendto(fd, buf, nlh->nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("sendto");
        close(fd);
        return 1;
    }

    unsigned char rbuf[1024];
    ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
    close(fd);
    if (n <= 0) {
        return 1;
    }
    struct nlmsghdr *rh = (struct nlmsghdr *)rbuf;
    if ((size_t)n >= NLMSG_LENGTH(sizeof(struct nlmsgerr)) &&
        rh->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr)) &&
        rh->nlmsg_type == NLMSG_ERROR) {
        struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(rh);
        if (err->error != 0) {
            fprintf(stderr, "NL80211_CMD_CONNECT error=%d\n", err->error);
            return 1;
        }
    }
    return 0;
}

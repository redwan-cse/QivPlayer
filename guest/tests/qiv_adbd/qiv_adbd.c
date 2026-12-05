/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Minimal static Linux guest ADB daemon speaking Android ADB wire protocol
 * (v0x01000001, 1 MiB MAXDATA) over QivPlayer's /dev/qiv_adb shmem transport.
 *
 * Supports:
 *   - A_CNXN handshake (1 MiB MAXDATA, features=cmd)
 *   - Concurrent shell:<cmd> and exec:<cmd> streams via /bin/sh -c
 *   - sync: file transfer service (STAT, SEND + streaming DATA + DONE, RECV, QUIT)
 *   - Clean EOF/session recovery on host TCP disconnect and zero-CPU blocking poll()
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <qiv/abi/qiv_adb_abi.h>

#define ADB_DEVICE_BANNER \
    "device::ro.product.name=qivplayer;ro.product.model=QivPlayer;" \
    "ro.product.device=qivplayer;features=cmd"

#define MAX_STREAMS 16
#define SHELL_READ_CHUNK 65536u
#define SYNC_RECV_CHUNK  65536u

enum stream_kind {
    STREAM_NONE = 0,
    STREAM_SHELL = 1,
    STREAM_SYNC = 2,
};

enum sync_state {
    SYNC_CMD_HDR = 0,
    SYNC_CMD_PATH = 1,
    SYNC_SEND_SUBHDR = 2,
    SYNC_SEND_DATA = 3,
    SYNC_RECV_ACTIVE = 4,
};

struct adb_stream {
    enum stream_kind kind;
    uint32_t local_id;
    uint32_t remote_id;
    bool awaiting_okay;

    /* STREAM_SHELL state */
    pid_t pid;
    int pipe_fd;

    /* STREAM_SYNC state */
    enum sync_state sstate;
    uint8_t shdr[8];
    size_t shdr_pos;
    char scmd[5];
    uint32_t sarg;
    char spath[4096];
    size_t spath_pos;
    int sfile_fd;
    uint32_t sdata_rem;
    bool ssend_failed;
    char sfail_msg[128];
};

static uint32_t g_next_local_id = 1;
static struct adb_stream g_streams[MAX_STREAMS];
static uint8_t g_rx_payload[QIV_ADB_MAX_PAYLOAD];
static uint8_t g_io_buf[SHELL_READ_CHUNK];

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static int send_adb_packet(int adb_fd, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                           const void *data, uint32_t data_len)
{
    struct QivAdbMessageHeader hdr;

    hdr.command = cmd;
    hdr.arg0 = arg0;
    hdr.arg1 = arg1;
    hdr.data_length = data_len;
    hdr.data_check = 0u; /* Skipped in ADB protocol v0x01000001 */
    hdr.magic = cmd ^ 0xFFFFFFFFu;

    if (write_all(adb_fd, &hdr, sizeof(hdr)) < 0)
        return -1;
    if (data_len > 0 && write_all(adb_fd, data, data_len) < 0)
        return -1;
    return 0;
}

static void close_stream(struct adb_stream *s)
{
    if (s->kind == STREAM_SHELL) {
        if (s->pipe_fd >= 0) {
            close(s->pipe_fd);
            s->pipe_fd = -1;
        }
        if (s->pid > 0) {
            int status = 0;
            if (waitpid(s->pid, &status, WNOHANG) == 0) {
                kill(s->pid, SIGTERM);
                waitpid(s->pid, &status, 0);
            }
            s->pid = -1;
        }
    } else if (s->kind == STREAM_SYNC) {
        if (s->sfile_fd >= 0) {
            close(s->sfile_fd);
            s->sfile_fd = -1;
        }
    }
    memset(s, 0, sizeof(*s));
    s->pipe_fd = -1;
    s->sfile_fd = -1;
    s->pid = -1;
}

static void close_all_streams(void)
{
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (g_streams[i].kind != STREAM_NONE)
            close_stream(&g_streams[i]);
    }
}

static struct adb_stream *alloc_stream(void)
{
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (g_streams[i].kind == STREAM_NONE) {
            memset(&g_streams[i], 0, sizeof(g_streams[i]));
            g_streams[i].pipe_fd = -1;
            g_streams[i].sfile_fd = -1;
            g_streams[i].pid = -1;
            if (g_next_local_id == 0)
                g_next_local_id = 1;
            g_streams[i].local_id = g_next_local_id++;
            return &g_streams[i];
        }
    }
    return NULL;
}

static struct adb_stream *find_stream(uint32_t local_id, uint32_t remote_id)
{
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (g_streams[i].kind != STREAM_NONE &&
            g_streams[i].local_id == local_id &&
            g_streams[i].remote_id == remote_id) {
            return &g_streams[i];
        }
    }
    return NULL;
}

static int sync_send_fail(int adb_fd, struct adb_stream *s, const char *msg)
{
    uint32_t mlen = (uint32_t)strlen(msg);
    uint8_t buf[256];

    if (mlen > sizeof(buf) - 8u)
        mlen = (uint32_t)(sizeof(buf) - 8u);
    memcpy(buf, "FAIL", 4);
    write_le32(buf + 4, mlen);
    memcpy(buf + 8, msg, mlen);
    return send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id, buf, 8u + mlen);
}

static int sync_send_okay(int adb_fd, struct adb_stream *s)
{
    uint8_t buf[8];

    memcpy(buf, "OKAY", 4);
    write_le32(buf + 4, 0u);
    return send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id, buf, sizeof(buf));
}

static int sync_handle_stat(int adb_fd, struct adb_stream *s)
{
    struct stat st;
    uint8_t resp[16];

    memcpy(resp, "STAT", 4);
    if (lstat(s->spath, &st) == 0) {
        write_le32(resp + 4, (uint32_t)st.st_mode);
        write_le32(resp + 8, (uint32_t)st.st_size);
        write_le32(resp + 12, (uint32_t)st.st_mtime);
    } else {
        write_le32(resp + 4, 0u);
        write_le32(resp + 8, 0u);
        write_le32(resp + 12, 0u);
    }
    return send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id, resp, sizeof(resp));
}

static int sync_begin_send(struct adb_stream *s)
{
    char *comma = strrchr(s->spath, ',');
    mode_t mode = 0644;

    if (comma) {
        *comma = '\0';
        unsigned long parsed = strtoul(comma + 1, NULL, 10);
        if (parsed != 0)
            mode = (mode_t)(parsed & 0777u);
    }

    s->ssend_failed = false;
    s->sfail_msg[0] = '\0';
    s->sfile_fd = open(s->spath, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, mode | 0600u);
    if (s->sfile_fd < 0) {
        s->ssend_failed = true;
        snprintf(s->sfail_msg, sizeof(s->sfail_msg), "open failed: %s", strerror(errno));
    }
    s->sstate = SYNC_SEND_SUBHDR;
    s->shdr_pos = 0;
    return 0;
}

static int sync_pump_recv(int adb_fd, struct adb_stream *s)
{
    if (s->sfile_fd < 0) {
        s->sstate = SYNC_CMD_HDR;
        s->shdr_pos = 0;
        return 0;
    }

    for (;;) {
        ssize_t n = read(s->sfile_fd, g_io_buf + 8, SYNC_RECV_CHUNK - 8);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(s->sfile_fd);
            s->sfile_fd = -1;
            s->sstate = SYNC_CMD_HDR;
            s->shdr_pos = 0;
            s->awaiting_okay = true;
            return sync_send_fail(adb_fd, s, "read error");
        }
        if (n == 0) {
            uint8_t done[8];
            close(s->sfile_fd);
            s->sfile_fd = -1;
            s->sstate = SYNC_CMD_HDR;
            s->shdr_pos = 0;
            memcpy(done, "DONE", 4);
            write_le32(done + 4, 0u);
            s->awaiting_okay = true;
            return send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id,
                                   done, sizeof(done));
        }
        memcpy(g_io_buf, "DATA", 4);
        write_le32(g_io_buf + 4, (uint32_t)n);
        s->awaiting_okay = true;
        return send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id,
                               g_io_buf, (uint32_t)(n + 8));
    }
}

static int sync_begin_recv(int adb_fd, struct adb_stream *s)
{
    s->sfile_fd = open(s->spath, O_RDONLY | O_CLOEXEC);
    if (s->sfile_fd < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "open failed: %s", strerror(errno));
        s->sstate = SYNC_CMD_HDR;
        s->shdr_pos = 0;
        s->awaiting_okay = true;
        return sync_send_fail(adb_fd, s, msg);
    }
    s->sstate = SYNC_RECV_ACTIVE;
    return sync_pump_recv(adb_fd, s);
}

static int sync_process_bytes(int adb_fd, struct adb_stream *s, const uint8_t *data, size_t len)
{
    size_t pos = 0;

    while (pos < len) {
        switch (s->sstate) {
        case SYNC_CMD_HDR: {
            size_t need = 8u - s->shdr_pos;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(s->shdr + s->shdr_pos, data + pos, take);
            s->shdr_pos += take;
            pos += take;
            if (s->shdr_pos == 8u) {
                memcpy(s->scmd, s->shdr, 4);
                s->scmd[4] = '\0';
                s->sarg = read_le32(s->shdr + 4);
                s->shdr_pos = 0;

                if (strcmp(s->scmd, "QUIT") == 0) {
                    (void)send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, s->local_id, s->remote_id,
                                          NULL, 0);
                    close_stream(s);
                    return 0;
                }
                if (s->sarg == 0 || s->sarg >= sizeof(s->spath)) {
                    if (sync_send_fail(adb_fd, s, "invalid sync path length") < 0)
                        return -1;
                    return 0;
                }
                s->spath_pos = 0;
                s->sstate = SYNC_CMD_PATH;
            }
            break;
        }
        case SYNC_CMD_PATH: {
            size_t need = (size_t)s->sarg - s->spath_pos;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(s->spath + s->spath_pos, data + pos, take);
            s->spath_pos += take;
            pos += take;
            if (s->spath_pos == (size_t)s->sarg) {
                s->spath[s->spath_pos] = '\0';
                if (strcmp(s->scmd, "STAT") == 0) {
                    s->sstate = SYNC_CMD_HDR;
                    if (sync_handle_stat(adb_fd, s) < 0)
                        return -1;
                } else if (strcmp(s->scmd, "SEND") == 0) {
                    sync_begin_send(s);
                } else if (strcmp(s->scmd, "RECV") == 0) {
                    if (sync_begin_recv(adb_fd, s) < 0)
                        return -1;
                } else {
                    s->sstate = SYNC_CMD_HDR;
                    if (sync_send_fail(adb_fd, s, "unsupported sync command") < 0)
                        return -1;
                }
            }
            break;
        }
        case SYNC_SEND_SUBHDR: {
            size_t need = 8u - s->shdr_pos;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(s->shdr + s->shdr_pos, data + pos, take);
            s->shdr_pos += take;
            pos += take;
            if (s->shdr_pos == 8u) {
                char sub[5];
                uint32_t arg = read_le32(s->shdr + 4);
                memcpy(sub, s->shdr, 4);
                sub[4] = '\0';
                s->shdr_pos = 0;

                if (strcmp(sub, "DATA") == 0) {
                    s->sdata_rem = arg;
                    if (s->sdata_rem > 0)
                        s->sstate = SYNC_SEND_DATA;
                } else if (strcmp(sub, "DONE") == 0) {
                    if (s->sfile_fd >= 0) {
                        if (fsync(s->sfile_fd) < 0 && !s->ssend_failed) {
                            s->ssend_failed = true;
                            snprintf(s->sfail_msg, sizeof(s->sfail_msg), "fsync failed: %s",
                                     strerror(errno));
                        }
                        if (close(s->sfile_fd) < 0 && !s->ssend_failed) {
                            s->ssend_failed = true;
                            snprintf(s->sfail_msg, sizeof(s->sfail_msg), "close failed: %s",
                                     strerror(errno));
                        }
                        s->sfile_fd = -1;
                        if (!s->ssend_failed && arg != 0) {
                            struct timeval tv[2];
                            tv[0].tv_sec = (time_t)arg;
                            tv[0].tv_usec = 0;
                            tv[1] = tv[0];
                            (void)utimes(s->spath, tv);
                        }
                    }
                    s->sstate = SYNC_CMD_HDR;
                    if (s->ssend_failed) {
                        if (sync_send_fail(adb_fd, s, s->sfail_msg) < 0)
                            return -1;
                    } else {
                        if (sync_send_okay(adb_fd, s) < 0)
                            return -1;
                    }
                } else {
                    if (s->sfile_fd >= 0) {
                        close(s->sfile_fd);
                        s->sfile_fd = -1;
                    }
                    s->sstate = SYNC_CMD_HDR;
                    if (sync_send_fail(adb_fd, s, "unexpected sync subcommand") < 0)
                        return -1;
                    return 0;
                }
            }
            break;
        }
        case SYNC_SEND_DATA: {
            size_t take = (len - pos < s->sdata_rem) ? (len - pos) : s->sdata_rem;
            if (!s->ssend_failed && s->sfile_fd >= 0) {
                if (write_all(s->sfile_fd, data + pos, take) < 0) {
                    s->ssend_failed = true;
                    snprintf(s->sfail_msg, sizeof(s->sfail_msg), "write failed: %s",
                             strerror(errno));
                }
            }
            pos += take;
            s->sdata_rem -= (uint32_t)take;
            if (s->sdata_rem == 0)
                s->sstate = SYNC_SEND_SUBHDR;
            break;
        }
        case SYNC_RECV_ACTIVE:
            return 0;
        }
    }
    return 0;
}

static int handle_open(int adb_fd, uint32_t remote_id, const char *service)
{
    if (strcmp(service, "sync:") == 0) {
        struct adb_stream *s = alloc_stream();
        if (!s)
            return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, 0, remote_id, NULL, 0);
        s->kind = STREAM_SYNC;
        s->remote_id = remote_id;
        s->sstate = SYNC_CMD_HDR;
        return send_adb_packet(adb_fd, QIV_ADB_CMD_OKAY, s->local_id, remote_id, NULL, 0);
    }

    const char *cmd = NULL;
    if (strncmp(service, "shell:", 6) == 0) {
        cmd = service + 6;
    } else if (strncmp(service, "exec:", 5) == 0) {
        cmd = service + 5;
    }

    if (cmd) {
        struct adb_stream *s = alloc_stream();
        if (!s)
            return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, 0, remote_id, NULL, 0);

        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC) < 0) {
            close_stream(s);
            return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, 0, remote_id, NULL, 0);
        }

        pid_t pid = fork();
        if (pid < 0) {
            close(pipefd[0]);
            close(pipefd[1]);
            close_stream(s);
            return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, 0, remote_id, NULL, 0);
        }
        if (pid == 0) {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                if (devnull > STDERR_FILENO)
                    close(devnull);
            }
            dup2(pipefd[1], STDOUT_FILENO);
            dup2(pipefd[1], STDERR_FILENO);
            close(pipefd[0]);
            close(pipefd[1]);
            /* O_CLOEXEC closes adb_fd and all other stream fds on exec. */
            if (cmd[0] == '\0')
                execl("/bin/sh", "sh", (char *)NULL);
            else
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }

        close(pipefd[1]);
        s->kind = STREAM_SHELL;
        s->remote_id = remote_id;
        s->pid = pid;
        s->pipe_fd = pipefd[0];
        s->awaiting_okay = false;
        return send_adb_packet(adb_fd, QIV_ADB_CMD_OKAY, s->local_id, remote_id, NULL, 0);
    }

    return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, 0, remote_id, NULL, 0);
}

static int dispatch_adb_packet(int adb_fd, const struct QivAdbMessageHeader *hdr,
                               const uint8_t *payload)
{
    if (hdr->magic != (hdr->command ^ 0xFFFFFFFFu) || hdr->data_length > QIV_ADB_MAX_PAYLOAD)
        return -1;

    switch (hdr->command) {
    case QIV_ADB_CMD_CNXN:
        close_all_streams();
        return send_adb_packet(adb_fd, QIV_ADB_CMD_CNXN, QIV_ADB_PROTOCOL_VERSION,
                               QIV_ADB_MAX_PAYLOAD, ADB_DEVICE_BANNER,
                               (uint32_t)strlen(ADB_DEVICE_BANNER));

    case QIV_ADB_CMD_OPEN: {
        char service[4096];
        size_t slen = hdr->data_length;
        if (slen >= sizeof(service))
            slen = sizeof(service) - 1u;
        memcpy(service, payload, slen);
        service[slen] = '\0';
        return handle_open(adb_fd, hdr->arg0, service);
    }

    case QIV_ADB_CMD_OKAY: {
        struct adb_stream *s = find_stream(hdr->arg1, hdr->arg0);
        if (s) {
            s->awaiting_okay = false;
            if (s->kind == STREAM_SYNC && s->sstate == SYNC_RECV_ACTIVE) {
                return sync_pump_recv(adb_fd, s);
            }
        }
        return 0;
    }

    case QIV_ADB_CMD_WRTE: {
        struct adb_stream *s = find_stream(hdr->arg1, hdr->arg0);
        if (!s)
            return send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, hdr->arg1, hdr->arg0, NULL, 0);

        if (send_adb_packet(adb_fd, QIV_ADB_CMD_OKAY, s->local_id, s->remote_id, NULL, 0) < 0)
            return -1;

        if (s->kind == STREAM_SYNC)
            return sync_process_bytes(adb_fd, s, payload, hdr->data_length);
        return 0;
    }

    case QIV_ADB_CMD_CLSE: {
        struct adb_stream *s = find_stream(hdr->arg1, hdr->arg0);
        if (s) {
            uint32_t lid = s->local_id;
            uint32_t rid = s->remote_id;
            close_stream(s);
            (void)send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, lid, rid, NULL, 0);
        }
        return 0;
    }

    default:
        return 0;
    }
}

static void run_session(int adb_fd)
{
    uint8_t hdr_buf[sizeof(struct QivAdbMessageHeader)];
    size_t hdr_pos = 0;
    size_t pay_pos = 0;
    bool reading_payload = false;
    struct QivAdbMessageHeader cur_hdr;

    memset(&cur_hdr, 0, sizeof(cur_hdr));

    for (;;) {
        struct pollfd pfds[1 + MAX_STREAMS];
        int pfd_stream[1 + MAX_STREAMS];
        nfds_t nfds = 0;

        pfds[nfds].fd = adb_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        pfd_stream[nfds] = -1;
        ++nfds;

        for (int i = 0; i < MAX_STREAMS; ++i) {
            if (g_streams[i].kind == STREAM_SHELL &&
                g_streams[i].pipe_fd >= 0 &&
                !g_streams[i].awaiting_okay) {
                pfds[nfds].fd = g_streams[i].pipe_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pfd_stream[nfds] = i;
                ++nfds;
            }
        }

        int rc = poll(pfds, nfds, -1);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (pfds[0].revents & (POLLERR | POLLNVAL))
            break;

        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            if (!reading_payload) {
                ssize_t n = read(adb_fd, hdr_buf + hdr_pos, sizeof(hdr_buf) - hdr_pos);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR)
                        continue;
                    break; /* Clean EOF on host TCP disconnect */
                }
                hdr_pos += (size_t)n;
                if (hdr_pos == sizeof(hdr_buf)) {
                    memcpy(&cur_hdr, hdr_buf, sizeof(cur_hdr));
                    hdr_pos = 0;
                    if (cur_hdr.magic != (cur_hdr.command ^ 0xFFFFFFFFu) ||
                        cur_hdr.data_length > QIV_ADB_MAX_PAYLOAD) {
                        break;
                    }
                    if (cur_hdr.data_length == 0) {
                        if (dispatch_adb_packet(adb_fd, &cur_hdr, g_rx_payload) < 0)
                            break;
                    } else {
                        pay_pos = 0;
                        reading_payload = true;
                    }
                }
            } else {
                ssize_t n = read(adb_fd, g_rx_payload + pay_pos, cur_hdr.data_length - pay_pos);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR)
                        continue;
                    break;
                }
                pay_pos += (size_t)n;
                if (pay_pos == cur_hdr.data_length) {
                    reading_payload = false;
                    pay_pos = 0;
                    if (dispatch_adb_packet(adb_fd, &cur_hdr, g_rx_payload) < 0)
                        break;
                }
            }
        }

        for (nfds_t k = 1; k < nfds; ++k) {
            if (pfds[k].revents == 0)
                continue;
            struct adb_stream *s = &g_streams[pfd_stream[k]];
            if (s->kind != STREAM_SHELL || s->pipe_fd < 0)
                continue;

            ssize_t n = read(s->pipe_fd, g_io_buf, sizeof(g_io_buf));
            if (n > 0) {
                if (send_adb_packet(adb_fd, QIV_ADB_CMD_WRTE, s->local_id, s->remote_id,
                                    g_io_buf, (uint32_t)n) < 0) {
                    close_all_streams();
                    return;
                }
                s->awaiting_okay = true;
            } else if (n == 0 || (n < 0 && errno != EINTR)) {
                uint32_t lid = s->local_id;
                uint32_t rid = s->remote_id;
                close_stream(s);
                if (send_adb_packet(adb_fd, QIV_ADB_CMD_CLSE, lid, rid, NULL, 0) < 0) {
                    close_all_streams();
                    return;
                }
            }
        }
    }

    close_all_streams();
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < MAX_STREAMS; ++i) {
        g_streams[i].pipe_fd = -1;
        g_streams[i].sfile_fd = -1;
        g_streams[i].pid = -1;
    }

    for (;;) {
        int adb_fd = open("/dev/qiv_adb", O_RDWR | O_CLOEXEC);
        if (adb_fd < 0) {
            if (errno == ENOENT || errno == ENODEV)
                return 0;
            usleep(50000);
            continue;
        }
        run_session(adb_fd);
        close(adb_fd);
    }
    return 0;
}

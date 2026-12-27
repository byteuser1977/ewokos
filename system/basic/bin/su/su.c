#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdbool.h>
#include <fcntl.h>
#include <string.h>
#include <poll.h>
#include <sys/errno.h>
#include <ewoksys/session.h>
#include <ewoksys/sudod.h>
#include <ewoksys/mstr.h>
#include <ewoksys/proc.h>
#include <ewoksys/ipc.h>
#include <ewoksys/proto.h>
#include <ewoksys/keydef.h>
#include <ewoksys/vfs.h>
#include <utils/telnet_console.h>

/*
 * su - switch to another user's login shell through sudod.
 *
 * The unprivileged client asks sudod (the privileged daemon) to switch to
 * the target account. Root callers switch without a password; other callers
 * must supply the target account's password, which sudod verifies through
 * sessiond. Terminal I/O is relayed over the same shm pipes sudo uses.
 */

#define PIPE_DEV_PATH "/dev/pipe0"

static telnet_console_t _telnet_console;

static int write_all_retry(int fd, const void* buf, size_t len) {
    const char* p = (const char*)buf;
    size_t off = 0;
    while(off < len) {
        ssize_t wr = write(fd, p + off, len - off);
        if(wr > 0) {
            off += (size_t)wr;
            continue;
        }
        if(errno == EAGAIN || errno == EINTR) {
            usleep(1000);
            continue;
        }
        if(wr == 0 && errno == 0)
            errno = EPIPE;
        return -1;
    }
    return 0;
}

static void input(str_t* s, bool show) {
    bool telnet = telnet_console_is_active();

    str_reset(s);
    char c;
    while(true) {
        int i = telnet ? telnet_console_read(0, &_telnet_console, &c) : read(0, &c, 1);
        if(i <= 0) {
            int err = errno;
            if(err == EAGAIN || err == EINTR) {
                usleep(30000);
                continue;
            }
            break;
        }

        c = telnet ? telnet_console_parse(&_telnet_console, (uint8_t)c) : (uint8_t)c;
        if(c == 0)
            continue;

        if(!telnet && c == '\r')
            c = '\n';

        if(c == KEY_BACKSPACE || c == CONSOLE_LEFT) {
            if(s->len > 0) {
                if(show) {
                    static const char erase_seq[3] = { CONSOLE_LEFT, ' ', CONSOLE_LEFT };
                    (void)write_all_retry(1, erase_seq, sizeof(erase_seq));
                }
                s->len--;
            }
        }
        else {
            char out = c;
            if(!show && c != '\n')
                out = '*';

            (void)write_all_retry(1, &out, 1);

            if(c == '\n')
                break;

            if(c > 27)
                str_addc(s, c);
        }
    }
}

static void usage(void) {
    printf("usage: su [-l] [-h] [user]\n");
}

/* Send one SUDOD_SU request and read the status (plus shm_in on success).
   Returns 0 on a transport success, -1 if sudod could not be reached. */
static int sudod_su_request(const char* target_user, const char* password,
                            int shm_out, int shm_err, int shm_ctl,
                            int* status, int* shm_in) {
    int pid = ipc_serv_get(IPC_SERV_SUDOD);
    if(pid < 0)
        return -1;

    proto_t in, out;
    PF->init(&in)
        ->adds(&in, target_user)
        ->adds(&in, password != NULL ? password : "")
        ->addi(&in, shm_out)
        ->addi(&in, shm_err)
        ->addi(&in, shm_ctl);
    PF->init(&out);

    int res = ipc_call(pid, SUDOD_SU, &in, &out);
    PF->clear(&in);
    if(res != 0) {
        PF->clear(&out);
        return -1;
    }

    *status = proto_read_int(&out);
    if(*status == SUDOD_OK)
        *shm_in = proto_read_int(&out);
    PF->clear(&out);
    return 0;
}

static void drain(int fd, int to_fd) {
    char b[4096];
    for(;;) {
        struct pollfd p = { fd, POLLIN, 0 };
        if(poll(&p, 1, 0) <= 0)
            return;
        ssize_t n = read(fd, b, sizeof(b));
        if(n > 0) {
            (void)write_all_retry(to_fd, b, (size_t)n);
            continue;
        }
        return;
    }
}

static int relay_and_wait(int in_w, int out_r, int err_r, int ctl_r) {
    char buf[4096];
    bool stdin_open = true;
    bool out_open = true;
    bool err_open = true;
    int32_t code = -1;

    for(;;) {
        struct pollfd pfds[4];
        int n = 0;
        if(stdin_open) {
            pfds[n].fd = 0; pfds[n].events = POLLIN; pfds[n].revents = 0; n++;
        }
        if(out_open) {
            pfds[n].fd = out_r; pfds[n].events = POLLIN; pfds[n].revents = 0; n++;
        }
        if(err_open) {
            pfds[n].fd = err_r; pfds[n].events = POLLIN; pfds[n].revents = 0; n++;
        }
        pfds[n].fd = ctl_r; pfds[n].events = POLLIN; pfds[n].revents = 0; n++;

        int rc = poll(pfds, n, -1);
        if(rc < 0) {
            if(errno == EINTR)
                continue;
            break;
        }
        if(rc == 0)
            continue;

        int idx = 0;
        if(stdin_open) {
            if(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = read(0, buf, sizeof(buf));
                if(r > 0) {
                    if(write_all_retry(in_w, buf, (size_t)r) != 0) {
                        close(in_w);
                        stdin_open = false;
                    }
                }
                else {
                    close(in_w);
                    stdin_open = false;
                }
            }
            idx++;
        }
        if(out_open) {
            if(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = read(out_r, buf, sizeof(buf));
                if(r > 0)
                    (void)write_all_retry(1, buf, (size_t)r);
                else {
                    close(out_r);
                    out_open = false;
                }
            }
            idx++;
        }
        if(err_open) {
            if(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = read(err_r, buf, sizeof(buf));
                if(r > 0)
                    (void)write_all_retry(2, buf, (size_t)r);
                else {
                    close(err_r);
                    err_open = false;
                }
            }
            idx++;
        }

        if(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR)) {
            drain(out_r, 1);
            drain(err_r, 2);
            if(read(ctl_r, &code, sizeof(code)) != (ssize_t)sizeof(code))
                code = -1;
            break;
        }
    }

    close(ctl_r);
    return (int)code;
}

int main(int argc, char* argv[]) {
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);
    telnet_console_init(&_telnet_console);

    const char* target_user = "root";
    int c;
    while((c = getopt(argc, argv, "lh")) != -1) {
        switch(c) {
        case 'l':
            break;
        case 'h':
            usage();
            return 0;
        default:
            usage();
            return 1;
        }
    }
    if(optind < argc && strcmp(argv[optind], "-") == 0)
        optind++;   /* "su -" means a login shell for root */
    if(optind < argc)
        target_user = argv[optind];

    str_t* pw = str_new("");
    if(getuid() != 0) {
        printf("Password: ");
        fflush(stdout);
        input(pw, false);
        printf("\n");
    }

    int out_r = open(PIPE_DEV_PATH, O_RDONLY);
    int err_r = open(PIPE_DEV_PATH, O_RDONLY);
    int ctl_r = open(PIPE_DEV_PATH, O_RDONLY);
    if(out_r < 0 || err_r < 0 || ctl_r < 0) {
        fprintf(stderr, "su: cannot create pipes\n");
        str_free(pw);
        return 1;
    }

    fsinfo_t oi, ei, ci;
    if(vfs_get_by_fd(out_r, &oi) != 0 || vfs_get_by_fd(err_r, &ei) != 0 ||
            vfs_get_by_fd(ctl_r, &ci) != 0) {
        fprintf(stderr, "su: cannot resolve pipes\n");
        str_free(pw);
        return 1;
    }
    int shm_out = (int32_t)oi.data;
    int shm_err = (int32_t)ei.data;
    int shm_ctl = (int32_t)ci.data;

    int status = SUDOD_ERR_INTERNAL;
    int shm_in = 0;
    if(sudod_su_request(target_user, pw->cstr, shm_out, shm_err, shm_ctl,
                        &status, &shm_in) != 0) {
        fprintf(stderr, "su: cannot contact sudod (is it running?)\n");
        str_free(pw);
        return 1;
    }
    str_free(pw);

    switch(status) {
    case SUDOD_OK:
        break;
    case SUDOD_ERR_USER:
        fprintf(stderr, "su: user %s does not exist\n", target_user);
        return 1;
    case SUDOD_ERR_PASSWORD:
    case SUDOD_NEED_PASSWORD:
        fprintf(stderr, "su: Authentication failure\n");
        return 1;
    default:
        fprintf(stderr, "su: sudod error (%d)\n", status);
        return 1;
    }

    int in_w = -1;
    if(vfs_pipe_attach(shm_in, &in_w) != 0) {
        fprintf(stderr, "su: cannot attach stdin\n");
        return 1;
    }

    int code = relay_and_wait(in_w, out_r, err_r, ctl_r);
    if(code < 0) {
        fprintf(stderr, "su: command failed to start (sudod worker error)\n");
        return 1;
    }
    return code;
}

#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/errno.h>
#include <ewoksys/vfs.h>
#include <ewoksys/core.h>
#include <ewoksys/proc.h>
#include <ewoksys/mstr.h>
#include <ewoksys/wait.h>

#include "shell.h"

#define AI_BRIDGE_MARKER "@@EWOK_AI_CMD@@"
#define AI_BRIDGE_MARKER_LEN 15
#define AI_BRIDGE_MAX_OUT (256 * 1024)
#define AI_GUARD_MAX_CMD 1024
#define AI_GUARD_ARG_MAX 64
#define AI_BRIDGE_TIMEOUT_MS 120000ULL
#define AI_BIN_PATH "/bin/ai"

static uint64_t ai_bridge_timeout_ms = AI_BRIDGE_TIMEOUT_MS;

static int write_all_bridge(int fd, const void* buf, size_t len) {
    const char* p = (const char*)buf;
    size_t off = 0;
    while(off < len) {
        ssize_t wr = write(fd, p + off, len - off);
        if(wr > 0) {
            off += (size_t)wr;
            continue;
        }
        if(errno == EAGAIN || errno == EINTR) {
            vfs_block_by_fd_timeout(fd, VFS_EVT_WR, 100*1000);
            continue;
        }
        if(wr == 0 && errno == 0)
            errno = EPIPE;
        return -1;
    }
    return 0;
}

static void bridge_out(const char* s) {
    (void)write_all_bridge(1, s, strlen(s));
}

static void close_pipe_fds(int a, int b) {
    if(a > 2)
        close(a);
    if(b > 2 && b != a)
        close(b);
}

static void bridge_close_exec_fds(void) {
    for(int fd = 3; fd < MAX_OPEN_FILE_PER_PROC; fd++) {
        if(fd == VFS_BACKUP_FD0)
            continue;
        close(fd);
    }
}

int ai_shell_enabled(int fd_in, const char* oneshot) {
    if(oneshot != NULL || _script_mode)
        return 0;
    const char* env = getenv("EWOK_AI_SHELL");
    if(env != NULL) {
        if(strcmp(env, "0") == 0)
            return 0;
        if(strcmp(env, "1") == 0)
            return (fd_in == 0) ? 1 : 0;
    }
    return (fd_in == 0 && isatty(0) == 1) ? 1 : 0;
}

static int has_unquoted_special(const char* s) {
    bool in_single = false;
    bool in_double = false;
    bool escaped = false;
    while(*s != 0) {
        char c = *s++;
        if(escaped) {
            escaped = false;
            continue;
        }
        if(c == '\\' && !in_single) {
            escaped = true;
            continue;
        }
        if(c == '\'' && !in_double) {
            in_single = !in_single;
            continue;
        }
        if(c == '"' && !in_single) {
            in_double = !in_double;
            continue;
        }
        if(!in_single && !in_double) {
            if(c == '|' || c == ';' || c == '&' || c == '>' || c == '<')
                return 1;
        }
    }
    return 0;
}

static int token_is(const char* p, size_t len, const char* word) {
    return (strlen(word) == len && strncmp(p, word, len) == 0) ? 1 : 0;
}

int ai_shell_should_handle(char* cmd) {
    if(cmd == NULL)
        return 0;
    char* p = cmd;
    while(*p == ' ' || *p == '\t')
        p++;
    if(*p == 0 || *p == '#')
        return 0;

    if(*p == '!') {
        char* s = p + 1;
        while(*s == ' ' || *s == '\t')
            s++;
        memmove(cmd, s, strlen(s) + 1);
        return 0;
    }

    if(has_unquoted_special(p))
        return 0;

    size_t tlen = 0;
    while(p[tlen] != 0 && p[tlen] != ' ' && p[tlen] != '\t')
        tlen++;

    if(token_is(p, tlen, "exit") || token_is(p, tlen, "cd") ||
       token_is(p, tlen, "export") || token_is(p, tlen, "history") ||
       token_is(p, tlen, "set_stdio"))
        return 0;

    if(p[0] == '/' || strncmp(p, "./", 2) == 0 || strncmp(p, "../", 3) == 0)
        return 0;

    if(tlen >= FS_FULL_NAME_MAX - 1)
        return 0;

    char tok[FS_FULL_NAME_MAX];
    char fname[FS_FULL_NAME_MAX];
    char full_cmd[FS_FULL_NAME_MAX];
    memcpy(tok, p, tlen);
    tok[tlen] = 0;
    if(find_exec(tok, fname, full_cmd) == 0)
        return 0;

    return 1;
}

static int is_env_assignment(const char* s) {
    const char* eq = strchr(s, '=');
    if(eq == NULL || eq == s)
        return 0;
    if(!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') || s[0] == '_'))
        return 0;
    for(const char* p = s + 1; p < eq; p++) {
        if(!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
             (*p >= '0' && *p <= '9') || *p == '_'))
            return 0;
    }
    return 1;
}

static const char* basename_of(const char* p) {
    const char* slash = strrchr(p, '/');
    return (slash != NULL) ? slash + 1 : p;
}

static int in_deny_list(const char* head) {
    static const char* const deny[] = {
        "reboot", "halt", "poweroff", "shutdown", "mkfs",
        "passwd", "su", "sudo", "mount", "umount", NULL
    };
    for(int i = 0; deny[i] != NULL; i++) {
        if(strcmp(deny[i], head) == 0)
            return 1;
    }
    return 0;
}

/* Same ';' splitter as ai_shell_run()'s execution loop below (tracks single
 * quotes, double quotes, and backslash escapes). */
static char* find_unquoted_semi_bridge(char* cmd) {
    bool in_single = false;
    bool in_double = false;
    bool escaped = false;
    while(*cmd != 0) {
        char c = *cmd;
        if(escaped) {
            escaped = false;
            cmd++;
            continue;
        }
        if(c == '\\' && !in_single) {
            escaped = true;
            cmd++;
            continue;
        }
        if(c == '\'' && !in_double) {
            in_single = !in_single;
            cmd++;
            continue;
        }
        if(c == '"' && !in_single) {
            in_double = !in_double;
            cmd++;
            continue;
        }
        if(!in_single && !in_double && c == ';')
            return cmd;
        cmd++;
    }
    return NULL;
}

/* Same pipe splitter as shell.c find_unquoted_pipe(): only '"' toggles inQ;
 * backslash and single quote are not special. */
static char* find_unquoted_pipe_bridge(char* cmd) {
    bool inQ = false;
    while(*cmd != 0) {
        if(*cmd == '"')
            inQ = !inQ;
        else if(!inQ && *cmd == '|')
            return cmd;
        cmd++;
    }
    return NULL;
}

/* Byte-for-byte equivalent of cmain.c read_cmain_arg(), collecting up to
 * max_tokens tokens (cmain ARG_MAX is 64). Each token consumes at least as
 * many source bytes as it writes to pool, so pool of strlen(s)+max_tokens+1
 * bytes never overflows. */
static int tokenize_cmain(const char* s, char* pool, char** tokens, int max_tokens) {
    size_t poff = 0;
    int nt = 0;
    const char* r = s;
    while(nt < max_tokens) {
        while(*r == ' ' || *r == '\t' || *r == '\n')
            r++;
        if(*r == 0)
            break;
        char* dst = pool + poff;
        tokens[nt++] = dst;
        int quoted = 0;
        while(*r != 0) {
            char c = *r++;
            if(!quoted && (c == ' ' || c == '\t' || c == '\n'))
                break;
            if(c == '"') {
                quoted = !quoted;
                continue;
            }
            if(c == '\\' && *r != 0)
                c = *r++;
            *dst++ = c;
        }
        *dst = 0;
        poff = (size_t)(dst - pool) + 1;
    }
    return nt;
}

static int is_blank_str(const char* s) {
    while(*s != 0) {
        if(*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n')
            return 0;
        s++;
    }
    return 1;
}

static int guard_pipe_stage(char* stage, char* reason, size_t rsz) {
    /* do_stage_cmd(): cut at first unquoted '>' or '<' (only '"' toggles inQ);
     * the remainder is only a redirection target, not command arguments. */
    bool inQ = false;
    for(char* q = stage; *q != 0; q++) {
        char c = *q;
        if(c == '"')
            inQ = !inQ;
        if(!inQ && (c == '>' || c == '<')) {
            *q = 0;
            break;
        }
    }
    if(is_blank_str(stage))
        return 0;

    char pool[AI_GUARD_MAX_CMD + AI_GUARD_ARG_MAX + 1];
    char* raw[AI_GUARD_ARG_MAX];
    int nraw = tokenize_cmain(stage, pool, raw, AI_GUARD_ARG_MAX);

    char* tokens[AI_GUARD_ARG_MAX];
    int nt = 0;
    int skipping_env = 1;
    for(int i = 0; i < nraw; i++) {
        char* clean = raw[i];
        if(skipping_env && is_env_assignment(clean))
            continue;
        skipping_env = 0;
        tokens[nt++] = clean;
    }

    if(nt == 0 || tokens[0][0] == 0) {
        snprintf(reason, rsz, "Subcommand command name is empty or contains only environment variable assignments after normalization; proposal rejected");
        return -1;
    }

    const char* head = basename_of(tokens[0]);
    if(head[0] == 0) {
        snprintf(reason, rsz, "Subcommand leading command name is empty; proposal rejected");
        return -1;
    }
    if(in_deny_list(head) || strncmp(head, "mkfs.", 5) == 0) {
        snprintf(reason, rsz,
                 "Subcommand leading command %s matches the deny_commands safety guardrail; proposal rejected", head);
        return -1;
    }
    if(strcmp(head, "rm") == 0) {
        int recursive = 0;
        int slash_target = 0;
        for(int i = 1; i < nt; i++) {
            const char* t = tokens[i];
            if(t[0] != '-')
                continue;
            if(t[1] == '-') {
                if(strcmp(t, "--recursive") == 0)
                    recursive = 1;
            }
            else if(strchr(t, 'r') != NULL || strchr(t, 'R') != NULL) {
                recursive = 1;
            }
        }
        for(int i = 1; i < nt; i++) {
            if(tokens[i][0] == '/')
                slash_target = 1;
        }
        if(recursive && slash_target) {
            snprintf(reason, rsz,
                     "rm recursive flag with an absolute-path / target triggers the safety guardrail; proposal rejected");
            return -1;
        }
    }
    if(strcmp(head, "dd") == 0) {
        for(int i = 1; i < nt; i++) {
            if(strncmp(tokens[i], "of=", 3) == 0) {
                snprintf(reason, rsz,
                         "dd includes an of= write target argument and triggers the safety guardrail; proposal rejected");
                return -1;
            }
        }
    }
    return 0;
}

static int guard_exec_segment(char* seg, char* reason, size_t rsz) {
    /* shell.c exec_segment(): skip leading ' '/'\t', skip empty or '#', strip
     * one '@', then check trailing '&' on that string (no second space skip). */
    while(*seg == ' ' || *seg == '\t')
        seg++;
    if(seg[0] == 0 || seg[0] == '#')
        return 0;
    if(seg[0] == '@')
        seg++;

    size_t len = strlen(seg);
    if(len > 0 && seg[len - 1] == '&')
        seg[len - 1] = 0;
    if(is_blank_str(seg))
        return 0;

    char* stage = seg;
    while(1) {
        char* psep = find_unquoted_pipe_bridge(stage);
        if(psep != NULL)
            *psep = 0;
        int rc = guard_pipe_stage(stage, reason, rsz);
        if(rc != 0)
            return rc;
        if(psep == NULL)
            break;
        stage = psep + 1;
    }
    return 0;
}

/* Match shell.c do_stage_cmd quoting rules (only `"` toggles quoting): reject any
 * unquoted redirection operator until a strict target whitelist exists. */
static int has_unquoted_redirection_bridge(const char* s) {
    bool in_q = false;
    while(*s != 0) {
        char c = *s++;
        if(c == '"') {
            in_q = !in_q;
        }
        else if(!in_q && (c == '>' || c == '<')) {
            return 1;
        }
    }
    return 0;
}

/* Per-command guard aligned with ai-core tools/guards.rs and the exact C shell
 * execution pipeline (exec_segment -> run_cmd/do_pipe_cmd -> do_stage_cmd ->
 * do_cmd/proc_exec -> cmain read_cmain_arg). Returns 0 when allowed, -1 when
 * rejected (reason filled with a user-facing explanation). */
static int guard_proposal(const char* cmd, char* reason, size_t rsz) {
    if(cmd == NULL)
        return -1;
    const char* p = cmd;
    while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if(*p == 0) {
        snprintf(reason, rsz, "Command is empty; proposal rejected");
        return -1;
    }
    size_t len = strlen(cmd);
    if(len > AI_GUARD_MAX_CMD) {
        snprintf(reason, rsz, "Command length %u exceeds the %d-byte limit",
                 (unsigned)len, AI_GUARD_MAX_CMD);
        return -1;
    }
    if(strchr(cmd, '\n') != NULL || strchr(cmd, '\r') != NULL) {
        snprintf(reason, rsz, "Command contains a newline; only single-line commands are allowed (separate multiple steps with ;)");
        return -1;
    }
    if(strstr(cmd, "&&") != NULL) {
        snprintf(reason, rsz, "Command contains &&; the EwokOS shell does not support &&, use ; to separate commands instead");
        return -1;
    }
    if(has_unquoted_redirection_bridge(cmd)) {
        snprintf(reason, rsz, "Command contains shell redirection (> or <); AI proposals must not redirect input/output until a strict target whitelist is implemented");
        return -1;
    }

    char buf[AI_GUARD_MAX_CMD + 1];
    memcpy(buf, cmd, len);
    buf[len] = 0;

    char* seg = buf;
    while(1) {
        char* sep = find_unquoted_semi_bridge(seg);
        if(sep != NULL)
            *sep = 0;
        int rc = guard_exec_segment(seg, reason, rsz);
        if(rc != 0)
            return rc;
        if(sep == NULL)
            break;
        seg = sep + 1;
    }
    return 0;
}

static void write_json_escaped(int fd, const char* s, int* err) {
    char out[256];
    size_t n = 0;
    static const char hex[] = "0123456789abcdef";
    while(*s != 0) {
        unsigned char c = (unsigned char)*s++;
        char esc[6];
        const char* put = NULL;
        size_t plen = 0;
        if(c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            put = esc;
            plen = 2;
        }
        else if(c == '\n' || c == '\r' || c == '\t') {
            esc[0] = '\\';
            esc[1] = (c == '\n') ? 'n' : (c == '\r') ? 'r' : 't';
            put = esc;
            plen = 2;
        }
        else if(c < 0x20) {
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = hex[(c >> 4) & 0xf];
            esc[5] = hex[c & 0xf];
            put = esc;
            plen = 6;
        }
        else {
            esc[0] = (char)c;
            put = esc;
            plen = 1;
        }
        if(n + plen > sizeof(out)) {
            if(write_all_bridge(fd, out, n) != 0)
                *err = 1;
            n = 0;
        }
        memcpy(out + n, put, plen);
        n += plen;
    }
    if(n > 0) {
        if(write_all_bridge(fd, out, n) != 0)
            *err = 1;
    }
}

static void bridge_audit(const char* cmd, int accepted, int exec_flag) {
    const char* home = getenv("HOME");
    if(home == NULL || home[0] == 0)
        home = "/home/root";

    char dir[FS_FULL_NAME_MAX];
    char path[FS_FULL_NAME_MAX + 32];
    snprintf(dir, sizeof(dir), "%s/.ai", home);
    snprintf(path, sizeof(path), "%s/audit.jsonl", dir);

    (void)mkdir(dir, 0700);
    (void)chmod(dir, 0700);

    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if(fd < 0) {
        const char* warn = "ai bridge: warning: cannot open audit.jsonl (audit failure ignored; execution unaffected)\n";
        (void)write_all_bridge(2, warn, strlen(warn));
        return;
    }
    (void)fchmod(fd, 0600);

    int err = 0;
    char hdr[160];
    int hn = snprintf(hdr, sizeof(hdr),
                      "{\"event\":\"shell_bridge\",\"exec\":%s,\"accepted\":%s,\"cmd\":\"",
                      exec_flag ? "true" : "false", accepted ? "true" : "false");
    if(hn > 0 && write_all_bridge(fd, hdr, (size_t)hn) != 0)
        err = 1;

    write_json_escaped(fd, cmd != NULL ? cmd : "", &err);

    struct timespec ts;
    uint64_t ms = 0;
    if(clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    char tail[64];
    int tn = snprintf(tail, sizeof(tail), "\",\"ts\":%llu}\n", (unsigned long long)ms);
    if(tn > 0 && write_all_bridge(fd, tail, (size_t)tn) != 0)
        err = 1;

    close(fd);
    if(err) {
        const char* warn = "ai bridge: warning: failed to write audit.jsonl (ignored)\n";
        (void)write_all_bridge(2, warn, strlen(warn));
    }
}

static uint64_t bridge_now_ms(void) {
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        if(clock_gettime(CLOCK_REALTIME, &ts) != 0)
            return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int ai_shell_run(const char* input) {
    if(access(AI_BIN_PATH, X_OK) != 0)
        return 0;

    int self_pid = getpid();
    char ai_cmdline[PROC_INFO_MAX_CMD_LEN];
    snprintf(ai_cmdline, sizeof(ai_cmdline),
             "%s ask --mode shell --session shell-%d", AI_BIN_PATH, self_pid);

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if(pipe(in_pipe) != 0)
        return 0;
    if(pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return 0;
    }

    int pid = fork();
    if(pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return 0;
    }

    if(pid == 0) {
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        close_pipe_fds(in_pipe[0], in_pipe[1]);
        close_pipe_fds(out_pipe[0], out_pipe[1]);
        bridge_close_exec_fds();

        const char* drop_uid = getenv("EWOK_AI_DROP_UID");
        if(drop_uid != NULL && drop_uid[0] != 0)
            (void)setuid((uid_t)atoi(drop_uid));

        if(proc_exec(ai_cmdline) != 0)
            _exit(127);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);

    (void)write_all_bridge(in_pipe[1], input, strlen(input));
    close(in_pipe[1]);

    /* Non-blocking drain with a monotonic total-deadline watchdog so a hung
     * /bin/ai cannot park the shell forever on read() or ewok_waitpid(). */
    int fl = fcntl(out_pipe[0], F_GETFL);
    if(fl >= 0)
        (void)fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);

    uint64_t deadline_ms = bridge_now_ms() + ai_bridge_timeout_ms;
    size_t cap = AI_BRIDGE_MAX_OUT;
    char* out = (char*)malloc(cap + 1);
    size_t got = 0;
    int timed_out = 0;
    while(1) {
        char drain[1024];
        void* dst = NULL;
        size_t want = 0;
        if(out != NULL) {
            if(got >= cap)
                break;
            dst = out + got;
            want = cap - got;
        }
        else {
            dst = drain;
            want = sizeof(drain);
        }
        if(bridge_now_ms() >= deadline_ms) {
            timed_out = 1;
            break;
        }
        ssize_t n = read(out_pipe[0], dst, want);
        if(n > 0) {
            if(out != NULL)
                got += (size_t)n;
            continue;
        }
        if(n == 0)
            break;
        if(errno == EINTR || errno == EAGAIN) {
            usleep(10000);
            continue;
        }
        break;
    }
    close(out_pipe[0]);
    if(timed_out) {
        (void)kill(pid, SIGKILL);
        (void)ewok_waitpid(pid);
        free(out);
        bridge_out("ai bridge: AI response timed out; child process terminated and falling back to the original shell\n");
        bridge_audit(input, 0, 0);
        return 0;
    }
    if(out != NULL)
        out[got] = 0;

    int code = ewok_waitpid(pid);
    if(code != 0 || out == NULL) {
        free(out);
        return 0;
    }

    char* proposal = NULL;
    size_t last_pos = 0, last_len = 0;
    int found = 0;
    int printed_any = 0;
    int last_nl = 1;

    size_t pos = 0;
    while(pos < got) {
        size_t end = pos;
        while(end < got && out[end] != '\n')
            end++;
        size_t ll = end - pos;
        int has_nl = (end < got) ? 1 : 0;

        int is_marker = (ll >= AI_BRIDGE_MARKER_LEN &&
                         memcmp(out + pos, AI_BRIDGE_MARKER, AI_BRIDGE_MARKER_LEN) == 0);
        if(is_marker) {
            size_t ts = pos + AI_BRIDGE_MARKER_LEN;
            size_t te = end;
            while(ts < te && (out[ts] == ' ' || out[ts] == '\t'))
                ts++;
            while(te > ts && (out[te-1] == ' ' || out[te-1] == '\t' || out[te-1] == '\r'))
                te--;
            if(te > ts) {
                last_pos = ts;
                last_len = te - ts;
                found = 1;
            }
        }
        else {
            if(ll > 0)
                (void)write_all_bridge(1, out + pos, ll);
            if(has_nl)
                (void)write_all_bridge(1, "\n", 1);
            printed_any = 1;
            last_nl = has_nl;
        }
        pos = has_nl ? end + 1 : got;
    }

    if(!found) {
        bridge_audit(input, 0, 0);
        free(out);
        return 1;
    }

    proposal = (char*)malloc(last_len + 1);
    if(proposal == NULL) {
        free(out);
        return 1;
    }
    memcpy(proposal, out + last_pos, last_len);
    proposal[last_len] = 0;
    free(out);

    if(printed_any && !last_nl)
        bridge_out("\n");

    char reason[256] = {0};
    if(guard_proposal(proposal, reason, sizeof(reason)) != 0) {
        bridge_out("AI proposed command rejected by safety guard (not executed): ");
        bridge_out(reason);
        bridge_out("\n");
        bridge_audit(proposal, 0, 0);
        free(proposal);
        return 1;
    }

    bridge_out("AI proposes to execute: ");
    bridge_out(proposal);
    bridge_out("\n");
    bridge_out("Execute? [y/N] ");

    str_t* confirm = str_new("");
    int gr = (confirm != NULL) ? cmd_gets(0, confirm) : -1;
    const char* cp = (confirm != NULL) ? confirm->cstr : "";
    while(*cp == ' ' || *cp == '\t')
        cp++;
    int accepted = (gr == 0 && (cp[0] == 'y' || cp[0] == 'Y')) ? 1 : 0;
    if(confirm != NULL)
        str_free(confirm);

    if(!accepted) {
        bridge_out("Cancelled\n");
        bridge_audit(proposal, 0, 0);
        free(proposal);
        return 1;
    }

    add_history(proposal);

    size_t plen = strlen(proposal);
    char* exec_copy = (char*)malloc(plen + 1);
    if(exec_copy != NULL) {
        memcpy(exec_copy, proposal, plen + 1);
        char* seg = exec_copy;
        while(_terminated == 0) {
            char* sep = find_unquoted_semi_bridge(seg);
            if(sep != NULL) {
                *sep = 0;
                exec_segment(seg);
                seg = sep + 1;
                continue;
            }
            exec_segment(seg);
            break;
        }
        free(exec_copy);
    }

    bridge_audit(proposal, 1, 1);
    free(proposal);
    return 1;
}

int ai_shell_try_handle(char* cmd, int fd_in, const char* oneshot) {
    if(!ai_shell_enabled(fd_in, oneshot))
        return 0;
    if(!ai_shell_should_handle(cmd))
        return 0;
    return ai_shell_run(cmd);
}

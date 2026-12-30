#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/errno.h>
#include <ewoksys/vfs.h>
#include <ewoksys/core.h>
#include <ewoksys/proc.h>
#include <ewoksys/mstr.h>
#include <ewoksys/wait.h>
#ifdef __ewokos__
#include <ewoksys/klog.h>
#endif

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
    if(fd_in != 0)
        return 0;
    if(isatty(0) == 1)
        return 1;
    /* sshd/telnetd drive the login shell through pipes, so stdin is not a
     * tty there; the remote console is still interactive (CONSOLE_ID is set
     * by the daemon) and needs the same command-vs-AI routing. */
    const char* cid = getenv("CONSOLE_ID");
    if(cid != NULL && (strcmp(cid, "ssh") == 0 || strcmp(cid, "telnet") == 0))
        return 1;
    return 0;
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

#define AI_POLICY_MAX_BYTES (1024 * 1024)
#define AI_POLICY_MAX_DEPTH 64
#define AI_POLICY_MAX_EXTRA_DENY 256

/* Heap-allocated string set holding the union of custom deny_commands entries from
 * all four config layers; bounded count and input bytes prevent unbounded growth. */
typedef struct {
    char* items[AI_POLICY_MAX_EXTRA_DENY];
    int count;
} ExtraDenyList;

typedef struct {
    const char* cur;
    const char* end;
} PolicyParser;

static void policy_extra_free(ExtraDenyList* list) {
    if(list == NULL)
        return;
    for(int i = 0; i < list->count; i++)
        free(list->items[i]);
    free(list);
}

static void policy_extra_rollback(ExtraDenyList* list, int saved_count) {
    while(list->count > saved_count) {
        list->count--;
        free(list->items[list->count]);
        list->items[list->count] = NULL;
    }
}

static int policy_extra_push(ExtraDenyList* list, char* item) {
    if(item == NULL)
        return -1;
    for(int i = 0; i < list->count; i++) {
        if(strcmp(list->items[i], item) == 0) {
            free(item);
            return 0;
        }
    }
    if(list->count >= AI_POLICY_MAX_EXTRA_DENY) {
        free(item);
        return -1;
    }
    list->items[list->count++] = item;
    return 0;
}

static int policy_hex4(const char* s, unsigned* value) {
    unsigned v = 0;
    for(int i = 0; i < 4; i++) {
        char c = s[i];
        unsigned d;
        if(c >= '0' && c <= '9')
            d = (unsigned)(c - '0');
        else if(c >= 'a' && c <= 'f')
            d = (unsigned)(c - 'a' + 10);
        else if(c >= 'A' && c <= 'F')
            d = (unsigned)(c - 'A' + 10);
        else
            return -1;
        v = (v << 4) | d;
    }
    *value = v;
    return 0;
}

/* Validate one raw UTF-8 sequence (reject overlong, surrogate, >U+10FFFF, truncation). */
static int policy_utf8_len(const char* p, const char* end) {
    unsigned char c = (unsigned char)p[0];
    int len = 0;
    if(c >= 0xc2 && c <= 0xdf)
        len = 2;
    else if(c >= 0xe0 && c <= 0xef)
        len = 3;
    else if(c >= 0xf0 && c <= 0xf4)
        len = 4;
    else
        return 0;
    if((size_t)(end - p) < (size_t)len)
        return 0;
    for(int i = 1; i < len; i++) {
        unsigned char cc = (unsigned char)p[i];
        if(cc < 0x80 || cc > 0xbf)
            return 0;
    }
    if(c == 0xe0 && (unsigned char)p[1] < 0xa0)
        return 0;
    if(c == 0xed && (unsigned char)p[1] >= 0xa0)
        return 0;
    if(c == 0xf0 && (unsigned char)p[1] < 0x90)
        return 0;
    if(c == 0xf4 && (unsigned char)p[1] >= 0x90)
        return 0;
    return len;
}

/* Strict JSON string decoder: returns malloc'd NUL-free string or NULL on invalid syntax/UTF-8/escape. */
static char* policy_parse_string(PolicyParser* ps) {
    if(ps->cur >= ps->end || *ps->cur != '"')
        return NULL;
    size_t cap = (size_t)(ps->end - ps->cur);
    char* out = (char*)malloc(cap + 1);
    if(out == NULL)
        return NULL;
    const char* s = ps->cur + 1;
    size_t n = 0;
    while(s < ps->end) {
        unsigned char c = (unsigned char)*s++;
        if(c == '"') {
            out[n] = 0;
            ps->cur = s;
            return out;
        }
        if(c < 0x20) {
            free(out);
            return NULL;
        }
        if(c == '\\') {
            if(s >= ps->end)
                break;
            char esc = *s++;
            char simple = 0;
            switch(esc) {
                case '"': simple = '"'; break;
                case '\\': simple = '\\'; break;
                case '/': simple = '/'; break;
                case 'b': simple = '\b'; break;
                case 'f': simple = '\f'; break;
                case 'n': simple = '\n'; break;
                case 'r': simple = '\r'; break;
                case 't': simple = '\t'; break;
                case 'u': {
                    unsigned cp = 0;
                    if((size_t)(ps->end - s) < 4 || policy_hex4(s, &cp) != 0)
                        goto fail;
                    s += 4;
                    if(cp >= 0xd800 && cp <= 0xdbff) {
                        if((size_t)(ps->end - s) < 6 || s[0] != '\\' || s[1] != 'u')
                            goto fail;
                        unsigned low = 0;
                        if(policy_hex4(s + 2, &low) != 0 || low < 0xdc00 || low > 0xdfff)
                            goto fail;
                        s += 6;
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    }
                    else if((cp >= 0xdc00 && cp <= 0xdfff) || cp == 0) {
                        goto fail;
                    }
                    if(cp < 0x80) {
                        out[n++] = (char)cp;
                    }
                    else if(cp < 0x800) {
                        out[n++] = (char)(0xc0 | (cp >> 6));
                        out[n++] = (char)(0x80 | (cp & 0x3f));
                    }
                    else if(cp < 0x10000) {
                        out[n++] = (char)(0xe0 | (cp >> 12));
                        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                        out[n++] = (char)(0x80 | (cp & 0x3f));
                    }
                    else {
                        out[n++] = (char)(0xf0 | (cp >> 18));
                        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3f));
                        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                        out[n++] = (char)(0x80 | (cp & 0x3f));
                    }
                    continue;
                }
                default:
                    goto fail;
            }
            out[n++] = simple;
        }
        else if(c < 0x80) {
            out[n++] = (char)c;
        }
        else {
            const char* start = s - 1;
            int ulen = policy_utf8_len(start, ps->end);
            if(ulen <= 0)
                goto fail;
            memcpy(out + n, start, (size_t)ulen);
            n += (size_t)ulen;
            s = start + ulen;
        }
    }
fail:
    free(out);
    return NULL;
}

static void policy_ws(PolicyParser* ps) {
    while(ps->cur < ps->end) {
        char c = *ps->cur;
        if(c != ' ' && c != '\t' && c != '\r' && c != '\n')
            break;
        ps->cur++;
    }
}

static int policy_skip_value(PolicyParser* ps, int depth) {
    if(depth > AI_POLICY_MAX_DEPTH)
        return -1;
    policy_ws(ps);
    if(ps->cur >= ps->end)
        return -1;
    char c = *ps->cur;
    if(c == '"') {
        char* s = policy_parse_string(ps);
        if(s == NULL)
            return -1;
        free(s);
        return 0;
    }
    if(c == '{') {
        ps->cur++;
        policy_ws(ps);
        if(ps->cur < ps->end && *ps->cur == '}') {
            ps->cur++;
            return 0;
        }
        while(1) {
            char* key = policy_parse_string(ps);
            if(key == NULL)
                return -1;
            free(key);
            policy_ws(ps);
            if(ps->cur >= ps->end || *ps->cur != ':')
                return -1;
            ps->cur++;
            if(policy_skip_value(ps, depth + 1) != 0)
                return -1;
            policy_ws(ps);
            if(ps->cur >= ps->end)
                return -1;
            if(*ps->cur == '}') {
                ps->cur++;
                return 0;
            }
            if(*ps->cur != ',')
                return -1;
            ps->cur++;
            policy_ws(ps);
        }
    }
    if(c == '[') {
        ps->cur++;
        policy_ws(ps);
        if(ps->cur < ps->end && *ps->cur == ']') {
            ps->cur++;
            return 0;
        }
        while(1) {
            if(policy_skip_value(ps, depth + 1) != 0)
                return -1;
            policy_ws(ps);
            if(ps->cur >= ps->end)
                return -1;
            if(*ps->cur == ']') {
                ps->cur++;
                return 0;
            }
            if(*ps->cur != ',')
                return -1;
            ps->cur++;
            policy_ws(ps);
        }
    }
    const char* lit = NULL;
    size_t llen = 0;
    if(c == 't') { lit = "true"; llen = 4; }
    else if(c == 'f') { lit = "false"; llen = 5; }
    else if(c == 'n') { lit = "null"; llen = 4; }
    if(lit != NULL) {
        if((size_t)(ps->end - ps->cur) < llen || memcmp(ps->cur, lit, llen) != 0)
            return -1;
        ps->cur += llen;
        return 0;
    }
    /* Strict RFC 8259 number grammar. */
    const char* p = ps->cur;
    if(p < ps->end && *p == '-')
        p++;
    if(p >= ps->end || *p < '0' || *p > '9')
        return -1;
    if(*p == '0') {
        p++;
        if(p < ps->end && *p >= '0' && *p <= '9')
            return -1;
    }
    else {
        while(p < ps->end && *p >= '0' && *p <= '9')
            p++;
    }
    if(p < ps->end && *p == '.') {
        p++;
        if(p >= ps->end || *p < '0' || *p > '9')
            return -1;
        while(p < ps->end && *p >= '0' && *p <= '9')
            p++;
    }
    if(p < ps->end && (*p == 'e' || *p == 'E')) {
        p++;
        if(p < ps->end && (*p == '+' || *p == '-'))
            p++;
        if(p >= ps->end || *p < '0' || *p > '9')
            return -1;
        while(p < ps->end && *p >= '0' && *p <= '9')
            p++;
    }
    ps->cur = p;
    return 0;
}

/* Mirror Rust json_str_array: non-string elements are skipped, string entries are unioned. */
static int policy_parse_deny_value(PolicyParser* ps, ExtraDenyList* extra, int depth) {
    policy_ws(ps);
    if(ps->cur >= ps->end || *ps->cur != '[')
        return policy_skip_value(ps, depth);
    ps->cur++;
    policy_ws(ps);
    if(ps->cur < ps->end && *ps->cur == ']') {
        ps->cur++;
        return 0;
    }
    while(1) {
        policy_ws(ps);
        if(ps->cur < ps->end && *ps->cur == '"') {
            char* item = policy_parse_string(ps);
            if(policy_extra_push(extra, item) != 0)
                return -1;
        }
        else if(policy_skip_value(ps, depth + 1) != 0) {
            return -1;
        }
        policy_ws(ps);
        if(ps->cur >= ps->end)
            return -1;
        if(*ps->cur == ']') {
            ps->cur++;
            return 0;
        }
        if(*ps->cur != ',')
            return -1;
        ps->cur++;
        policy_ws(ps);
    }
}

static int policy_parse_top(PolicyParser* ps, ExtraDenyList* extra) {
    policy_ws(ps);
    if(ps->cur >= ps->end || *ps->cur != '{')
        return -1;
    ps->cur++;
    policy_ws(ps);
    if(ps->cur < ps->end && *ps->cur == '}') {
        ps->cur++;
        policy_ws(ps);
        return ps->cur == ps->end ? 0 : -1;
    }
    while(1) {
        policy_ws(ps);
        char* key = policy_parse_string(ps);
        if(key == NULL)
            return -1;
        policy_ws(ps);
        if(ps->cur >= ps->end || *ps->cur != ':') {
            free(key);
            return -1;
        }
        ps->cur++;
        int rc = 0;
        if(strcmp(key, "deny_commands") == 0)
            rc = policy_parse_deny_value(ps, extra, 1);
        else
            rc = policy_skip_value(ps, 1);
        free(key);
        if(rc != 0)
            return -1;
        policy_ws(ps);
        if(ps->cur >= ps->end)
            return -1;
        if(*ps->cur == '}') {
            ps->cur++;
            policy_ws(ps);
            return ps->cur == ps->end ? 0 : -1;
        }
        if(*ps->cur != ',')
            return -1;
        ps->cur++;
    }
}

/* Malformed/missing policy files never remove default deny entries (fail-closed defaults preserved). */
static void load_policy_deny_file(const char* path, ExtraDenyList* extra) {
    int fd = open(path, O_RDONLY);
    if(fd < 0)
        return;
    char* buf = (char*)malloc(AI_POLICY_MAX_BYTES + 1);
    if(buf == NULL) {
        close(fd);
        return;
    }
    size_t len = 0;
    int io_err = 0;
    while(len < AI_POLICY_MAX_BYTES) {
        ssize_t n = read(fd, buf + len, AI_POLICY_MAX_BYTES - len);
        if(n > 0) {
            len += (size_t)n;
            continue;
        }
        if(n < 0 && errno == EINTR)
            continue;
        if(n < 0)
            io_err = 1;
        break;
    }
    char extra_byte = 0;
    ssize_t overflow_n = 0;
    if(!io_err && len == AI_POLICY_MAX_BYTES) {
        overflow_n = read(fd, &extra_byte, 1);
        if(overflow_n != 0)
            io_err = 1;
    }
    close(fd);

    int saved_count = extra->count;
    int valid = !io_err && len > 0 && memchr(buf, 0, len) == NULL;
    PolicyParser ps = {buf, buf + len};
    if(valid && policy_parse_top(&ps, extra) != 0)
        valid = 0;
    free(buf);
    if(!valid) {
        policy_extra_rollback(extra, saved_count);
        char warn[FS_FULL_NAME_MAX + 96];
        int wn = snprintf(warn, sizeof(warn),
                "ai bridge: warning: invalid policy JSON in %s; custom deny_commands from this file ignored\n", path);
        if(wn > 0) {
            size_t wl = (size_t)wn < sizeof(warn) ? (size_t)wn : sizeof(warn) - 1;
            if(write(2, warn, wl) < 0) {
                /* Warning output is best-effort and never changes guard decisions. */
            }
        }
    }
}

static void load_extra_deny(ExtraDenyList* extra) {
    load_policy_deny_file("/etc/ai/ai.json", extra);
    load_policy_deny_file("/etc/ai/policy.json", extra);

    /* Match pathutil::home_dir for ASCII env paths: trim leading/trailing space/tab/CR/LF, trim trailing '/', fallback /home/root. */
    const char* raw = getenv("HOME");
    if(raw == NULL)
        raw = "";
    const char* start = raw;
    while(*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        start++;
    const char* end = raw + strlen(raw);
    while(end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        end--;

    size_t path_cap = FS_FULL_NAME_MAX + 32;
    char* path = (char*)malloc(path_cap);
    if(path == NULL)
        return;
    size_t hlen = (size_t)(end - start);
    size_t prefix_cap = path_cap - 32;
    int ok = 1;
    if(hlen == 0) {
        memcpy(path, "/home/root", 11);
        hlen = 10;
    }
    else if(hlen <= prefix_cap) {
        memmove(path, start, hlen);
        path[hlen] = 0;
        while(hlen > 1 && path[hlen - 1] == '/')
            hlen--;
        path[hlen] = 0;
    }
    else {
        /* Overlong HOME cannot form a bounded policy path; skip custom user files while keeping defaults. */
        ok = 0;
    }
    if(ok) {
        const char* sep = (hlen == 1 && path[0] == '/') ? "" : "/";
        size_t room = path_cap - hlen;
        int n1 = snprintf(path + hlen, room, "%s.ai/ai.json", sep);
        if(n1 > 0 && (size_t)n1 < room)
            load_policy_deny_file(path, extra);
        int n2 = snprintf(path + hlen, room, "%s.ai/policy.json", sep);
        if(n2 > 0 && (size_t)n2 < room)
            load_policy_deny_file(path, extra);
    }
    free(path);
}

static int in_deny_list(const char* head, const ExtraDenyList* extra) {
    static const char* const deny[] = {
        "reboot", "halt", "poweroff", "shutdown", "mkfs",
        "passwd", "su", "sudo", "mount", "umount", NULL
    };
    for(int i = 0; deny[i] != NULL; i++) {
        if(strcmp(deny[i], head) == 0)
            return 1;
    }
    if(extra != NULL) {
        for(int i = 0; i < extra->count; i++) {
            if(strcmp(extra->items[i], head) == 0)
                return 1;
        }
    }
    return 0;
}

/* Byte-for-byte equivalent of shell.c find_unquoted_semicolon (also used by ai_shell_run):
 * ONLY double quote toggles quoting; single quotes and backslashes do not protect ';'. */
static char* find_unquoted_semi_bridge(char* cmd) {
    bool inQ = false;
    while(*cmd != 0) {
        if(*cmd == '"')
            inQ = !inQ;
        else if(!inQ && *cmd == ';')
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

/* EwokOS rm.c expand_long_option() accepts unambiguous prefixes of long options;
 * "recursive" is the only long option starting with 'r', so any "--r..." prefix
 * (optionally followed by "=...") enables recursive deletion. */
static int rm_long_option_is_recursive(const char* tok) {
    if(tok[0] != '-' || tok[1] != '-' || tok[2] == 0)
        return 0;
    const char* name = tok + 2;
    size_t name_len = 0;
    while(name[name_len] != 0 && name[name_len] != '=')
        name_len++;
    if(name_len == 0)
        return 0;
    const char* full = "recursive";
    size_t full_len = strlen(full);
    if(name_len > full_len)
        return 0;
    return strncmp(full, name, name_len) == 0;
}

/* True when an rm operand makes recursive deletion unsafe to approve statically:
 * absolute/home path, "."/".." (including any ".." path segment), or a glob wildcard. */
static int rm_target_is_broad(const char* t) {
    if(t[0] == '/' || t[0] == '~')
        return 1;
    if(strcmp(t, ".") == 0)
        return 1;
    if(strchr(t, '*') != NULL || strchr(t, '?') != NULL ||
       strchr(t, '[') != NULL || strchr(t, ']') != NULL ||
       strchr(t, '$') != NULL || strchr(t, '`') != NULL ||
       strchr(t, '(') != NULL || strchr(t, ')') != NULL)
        return 1;
    const char* p = t;
    while(1) {
        const char* slash = strchr(p, '/');
        size_t seg_len = (slash == NULL) ? strlen(p) : (size_t)(slash - p);
        if(seg_len == 2 && p[0] == '.' && p[1] == '.')
            return 1;
        if(slash == NULL)
            break;
        p = slash + 1;
    }
    return 0;
}

typedef struct {
    int saw_cd;
    int saw_recursive_rm;
} GuardCrossState;

static int guard_pipe_stage(char* stage, char* reason, size_t rsz,
                            const ExtraDenyList* extra, GuardCrossState* state) {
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
    if(in_deny_list(head, extra) || strncmp(head, "mkfs.", 5) == 0) {
        snprintf(reason, rsz,
                 "Subcommand leading command %s matches the deny_commands safety guardrail; proposal rejected", head);
        return -1;
    }
    if(strcmp(head, "cd") == 0 && state != NULL)
        state->saw_cd = 1;
    if(strcmp(head, "rm") == 0) {
        int recursive = 0;
        int broad_target = 0;
        int after_double_dash = 0;
        for(int i = 1; i < nt; i++) {
            const char* t = tokens[i];
            if(!after_double_dash && strcmp(t, "--") == 0) {
                after_double_dash = 1;
                continue;
            }
            if(!after_double_dash && t[0] == '-' && t[1] == '-') {
                if(rm_long_option_is_recursive(t))
                    recursive = 1;
                continue;
            }
            if(!after_double_dash && t[0] == '-' && t[1] != 0) {
                if(strchr(t, 'r') != NULL || strchr(t, 'R') != NULL)
                    recursive = 1;
                continue;
            }
            if(rm_target_is_broad(t))
                broad_target = 1;
        }
        if(recursive && state != NULL)
            state->saw_recursive_rm = 1;
        if(recursive && broad_target) {
            snprintf(reason, rsz,
                     "rm with a recursive flag and a broad target (absolute path, home, parent path, or wildcard) matched the safety guardrail; proposal rejected");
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

static int guard_exec_segment(char* seg, char* reason, size_t rsz,
                              const ExtraDenyList* extra, GuardCrossState* state) {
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
        int rc = guard_pipe_stage(stage, reason, rsz, extra, state);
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
    /* Match Rust/ai.sh: reject C0 controls (except tab) and DEL to prevent terminal spoofing and byte-semantic shifts. */
    for(const unsigned char* cp = (const unsigned char*)cmd; *cp != 0; cp++) {
        if((*cp < 0x20 && *cp != '\t') || *cp == 0x7f) {
            snprintf(reason, rsz, "Command contains disallowed control characters (only tab is permitted); proposal rejected");
            return -1;
        }
    }
    size_t len = strlen(cmd);
    if(len > AI_GUARD_MAX_CMD) {
        snprintf(reason, rsz, "Command length %u exceeds the %d-byte limit; proposal rejected",
                 (unsigned)len, AI_GUARD_MAX_CMD);
        return -1;
    }
    if(strchr(cmd, '\n') != NULL || strchr(cmd, '\r') != NULL) {
        snprintf(reason, rsz, "Command contains a newline; only single-line commands are allowed (separate multiple steps with ;); proposal rejected");
        return -1;
    }
    if(strstr(cmd, "&&") != NULL) {
        snprintf(reason, rsz, "Command contains &&; the EwokOS shell does not support &&, use ; to separate commands instead; proposal rejected");
        return -1;
    }
    if(has_unquoted_redirection_bridge(cmd)) {
        snprintf(reason, rsz, "Command contains shell redirection (> or <); AI proposals must not redirect input/output until a strict target whitelist is implemented; proposal rejected");
        return -1;
    }

    ExtraDenyList* extra = (ExtraDenyList*)calloc(1, sizeof(ExtraDenyList));
    if(extra == NULL) {
        snprintf(reason, rsz, "Cannot allocate custom deny list; failing closed, proposal rejected");
        return -1;
    }
    load_extra_deny(extra);

    char buf[AI_GUARD_MAX_CMD + 1];
    memcpy(buf, cmd, len);
    buf[len] = 0;

    int result = 0;
    GuardCrossState cross = {0, 0};
    char* seg = buf;
    while(1) {
        char* sep = find_unquoted_semi_bridge(seg);
        if(sep != NULL)
            *sep = 0;
        int rc = guard_exec_segment(seg, reason, rsz, extra, &cross);
        if(rc != 0) {
            result = rc;
            break;
        }
        if(sep == NULL)
            break;
        seg = sep + 1;
    }
    if(result == 0 && cross.saw_cd && cross.saw_recursive_rm) {
        snprintf(reason, rsz,
                 "recursive rm combined with cd in the same proposal matched the safety guardrail; proposal rejected");
        result = -1;
    }
    policy_extra_free(extra);
    return result;
}

/* Number of bytes in a valid UTF-8 sequence starting at s, or 0 when invalid.
 * Rejects overlong forms, UTF-16 surrogates and > U+10FFFF, matching JSON's
 * requirement that audit lines stay valid UTF-8. */
static int utf8_seq_len(const unsigned char* s) {
    unsigned char c = s[0];
    if(c < 0x80)
        return 1;
    if(c >= 0xC2 && c <= 0xDF) {
        return ((s[1] & 0xC0) == 0x80) ? 2 : 0;
    }
    if(c >= 0xE0 && c <= 0xEF) {
        if((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80)
            return 0;
        if(c == 0xE0 && s[1] < 0xA0)
            return 0;
        if(c == 0xED && s[1] >= 0xA0)
            return 0;
        return 3;
    }
    if(c >= 0xF0 && c <= 0xF4) {
        if((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80)
            return 0;
        if(c == 0xF0 && s[1] < 0x90)
            return 0;
        if(c == 0xF4 && s[1] >= 0x90)
            return 0;
        return 4;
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
        else if(c < 0x20 || c == 0x7f) {
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = hex[(c >> 4) & 0xf];
            esc[5] = hex[c & 0xf];
            put = esc;
            plen = 6;
        }
        else if(c < 0x80) {
            esc[0] = (char)c;
            put = esc;
            plen = 1;
        }
        else {
            int slen = utf8_seq_len((const unsigned char*)(s - 1));
            if(slen > 1) {
                memcpy(esc, s - 1, (size_t)slen);
                s += slen - 1;
                put = esc;
                plen = (size_t)slen;
            }
            else {
                /* Invalid byte: escape its raw value so the audit line stays valid JSON/UTF-8. */
                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0xf];
                esc[5] = hex[c & 0xf];
                put = esc;
                plen = 6;
            }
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

static void bridge_audit_warn(const char* msg) {
    (void)write_all_bridge(2, msg, strlen(msg));
}

static void bridge_audit(const char* cmd, int accepted, int exec_flag) {
    const char* home = getenv("HOME");
    if(home == NULL || home[0] == 0)
        home = "/home/root";

    char dir[FS_FULL_NAME_MAX];
    char path[FS_FULL_NAME_MAX + 32];
    int dn = snprintf(dir, sizeof(dir), "%s/.ai", home);
    if(dn < 0 || (size_t)dn >= sizeof(dir)) {
        bridge_audit_warn("ai bridge: warning: HOME path too long for audit.jsonl (audit failure ignored; execution unaffected)\n");
        return;
    }
    int pn = snprintf(path, sizeof(path), "%s/audit.jsonl", dir);
    if(pn < 0 || (size_t)pn >= sizeof(path)) {
        bridge_audit_warn("ai bridge: warning: audit.jsonl path too long (audit failure ignored; execution unaffected)\n");
        return;
    }

    struct stat st;
    if(lstat(dir, &st) == 0 && !S_ISDIR(st.st_mode)) {
        bridge_audit_warn("ai bridge: warning: ~/.ai is not a real directory (symlink or file rejected; audit failure ignored)\n");
        return;
    }
    (void)mkdir(dir, 0700);
    if(lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        bridge_audit_warn("ai bridge: warning: cannot create ~/.ai directory (audit failure ignored; execution unaffected)\n");
        return;
    }
    (void)chmod(dir, 0700);

    if(lstat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
        bridge_audit_warn("ai bridge: warning: audit.jsonl is a symlink or non-regular file (rejected; audit failure ignored)\n");
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if(fd < 0) {
        bridge_audit_warn("ai bridge: warning: cannot open audit.jsonl (audit failure ignored; execution unaffected)\n");
        return;
    }
    if(fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        bridge_audit_warn("ai bridge: warning: audit.jsonl is not a regular file (rejected; audit failure ignored)\n");
        return;
    }
    (void)fchmod(fd, 0600);

    int err = 0;
    char hdr[160];
    int hn = snprintf(hdr, sizeof(hdr),
                      "{\"event\":\"shell_bridge\",\"exec\":%s,\"accepted\":%s,\"cmd\":\"",
                      exec_flag ? "true" : "false", accepted ? "true" : "false");
    if(hn <= 0 || (size_t)hn >= sizeof(hdr)) {
        close(fd);
        bridge_audit_warn("ai bridge: warning: audit header format failure (audit failure ignored)\n");
        return;
    }
    if(write_all_bridge(fd, hdr, (size_t)hn) != 0)
        err = 1;

    write_json_escaped(fd, cmd != NULL ? cmd : "", &err);

    struct timespec ts;
    uint64_t ms = 0;
    if(clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    char tail[64];
    int tn = snprintf(tail, sizeof(tail), "\",\"ts\":%llu}\n", (unsigned long long)ms);
    if(tn <= 0 || (size_t)tn >= sizeof(tail)) {
        err = 1;
    }
    else if(write_all_bridge(fd, tail, (size_t)tn) != 0)
        err = 1;

    close(fd);
    if(err) {
        const char* warn = "ai bridge: warning: failed to write audit.jsonl (ignored)\n";
        (void)write_all_bridge(2, warn, strlen(warn));
    }
#ifdef __ewokos__
    klog("ai-bridge audit: exec=%d accepted=%d status=%s", exec_flag, accepted, err ? "write-failed" : "ok");
#endif
}

static uint64_t bridge_now_ms(void) {
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        if(clock_gettime(CLOCK_REALTIME, &ts) != 0)
            return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Reap the child within the shared deadline using WNOHANG polling so a child
 * that stops exiting can never park the shell past the watchdog (P1-7).
 * Returns 1 when reaped (raw wait status in *code_out; 0 means success),
 * 0 when the deadline expired first. */
static int wait_child_until(int pid, uint64_t deadline_ms, int* code_out) {
    while(1) {
        int status = 0;
        pid_t r = waitpid((pid_t)pid, &status, WNOHANG);
        if(r == (pid_t)pid) {
            if(code_out != NULL)
                *code_out = status;
            return 1;
        }
        if(r < 0) {
            /* ECHILD: already reaped or gone; treat as failed so the shell falls back. */
            if(code_out != NULL)
                *code_out = -1;
            return 1;
        }
        if(bridge_now_ms() >= deadline_ms)
            return 0;
        usleep(10000);
    }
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
    in_pipe[0] = -1;
    close(out_pipe[1]);
    out_pipe[1] = -1;

    /* One monotonic total-deadline watchdog covers stdin write, stdout drain and
     * child reaping so a hung /bin/ai cannot park the shell in write(), read() or
     * waitpid() (P1-7). */
    uint64_t deadline_ms = bridge_now_ms() + ai_bridge_timeout_ms;
    int in_fl = fcntl(in_pipe[1], F_GETFL);
    if(in_fl >= 0)
        (void)fcntl(in_pipe[1], F_SETFL, in_fl | O_NONBLOCK);
    int out_fl = fcntl(out_pipe[0], F_GETFL);
    if(out_fl >= 0)
        (void)fcntl(out_pipe[0], F_SETFL, out_fl | O_NONBLOCK);

    int timed_out = 0;
    size_t in_len = strlen(input);
    size_t in_off = 0;
    while(in_off < in_len) {
        if(bridge_now_ms() >= deadline_ms) {
            timed_out = 1;
            break;
        }
        ssize_t wr = write(in_pipe[1], input + in_off, in_len - in_off);
        if(wr > 0) {
            in_off += (size_t)wr;
            continue;
        }
        if(wr < 0 && (errno == EAGAIN || errno == EINTR)) {
            usleep(10000);
            continue;
        }
        if(wr < 0 && errno == EPIPE)
            break; /* child closed stdin: keep draining its output/status */
        break;
    }
    close(in_pipe[1]);
    in_pipe[1] = -1;

    size_t cap = AI_BRIDGE_MAX_OUT;
    char* out = (char*)malloc(cap + 1);
    size_t got = 0;
    if(!timed_out) {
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
    }
    close(out_pipe[0]);
    out_pipe[0] = -1;

    int wait_status = 0;
    if(!timed_out) {
        /* Even after stdout EOF or hitting the output cap, wait only until the
         * shared deadline; a child that closed stdout and hangs is killed below. */
        if(!wait_child_until(pid, deadline_ms, &wait_status))
            timed_out = 1;
    }
    if(timed_out) {
        (void)kill(pid, SIGKILL);
        uint64_t reap_deadline = bridge_now_ms() + 2000ULL;
        while(!wait_child_until(pid, reap_deadline, &wait_status)) {
            (void)kill(pid, SIGKILL);
            if(bridge_now_ms() >= reap_deadline)
                break;
        }
        free(out);
        bridge_out("ai bridge: AI response timed out; child process terminated and falling back to the original shell\n");
        bridge_audit(input, 0, 0);
        return 0;
    }
    if(out != NULL)
        out[got] = 0;

    int code = wait_status;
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
    while(*cp == ' ' || *cp == '\t' || *cp == '\r' || *cp == '\n')
        cp++;
    const char* cend = cp;
    while(*cend != 0 && *cend != ' ' && *cend != '\t' && *cend != '\r' && *cend != '\n')
        cend++;
    int accepted = (gr == 0 && (cend - cp) == 1 && (cp[0] == 'y' || cp[0] == 'Y')) ? 1 : 0;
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

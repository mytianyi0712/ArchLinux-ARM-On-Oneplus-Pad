/*
 * pam_face — OPD2407 前摄人脸认证的 PAM 模块。
 *
 * 认证委托给 opdface 守护进程（/run/opdface/ctl.sock），成功后从
 * /var/lib/opdface/<user>.secret 取出登录口令写入 PAM_AUTHTOK，后面的
 * pam_kwallet5 等模块就能用同一个口令解锁密钥环。守护进程不可用时返回
 * PAM_IGNORE，密码路径完全不受影响。
 *
 * 参数：
 *   user=NAME     指定认证用户（默认取 PAM 用户）
 *   timeout=SEC   认证超时，默认 8
 *   debug         把结果写进 syslog 的 debug 级
 *   liveness      要求眨眼活体（本机当前不用：RGB 前摄挡不住回放，且活体
 *                 会拉长认证时间，与"快速解锁"的目的相反）
 *   max_age=SEC   密码有效期的上限，默认 259200（72 小时）；0 关闭时限检查
 *   no_policy    关闭开机/时限门禁（仅排障用）
 *
 * 门禁（2026-12-11）：人脸只做"快速解锁"，不能成为唯一的凭据。
 *   - 开机后第一次认证必须是密码：记录里的 boot_id 与本次启动不符时，
 *     人脸直接返回 PAM_IGNORE，落回密码栈；
 *   - 每 72 小时必须重新输入一次密码：记录里的时间戳超期时同样落回密码栈。
 *   记录由 /usr/local/sbin/opdface-note-session 在 session 阶段写入（只有
 *   认证成功的 session 才会跑到那里），人脸成功时通过 OPDFACE_METHOD 告诉
 *   该脚本不要刷新时间戳。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <security/pam_ext.h>
#include <security/pam_modules.h>
#include <security/pam_modutil.h>

#define OPDFACE_SOCKET "/run/opdface/ctl.sock"
#define OPDFACE_STATE "/var/lib/opdface"
#define OPDFACE_SECRET_MAX 512
#define OPDFACE_MAX_AGE 259200  /* 72 h: password must be re-entered by then */

/* Read the boot id of this boot; 0 on success. */
static int read_boot_id(char *out, size_t len)
{
    const char *path = "/proc/sys/kernel/random/boot_id";
    int fd;
    ssize_t n;
    size_t i;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = read(fd, out, len - 1);
    close(fd);
    if (n <= 0)
        return -1;
    out[n] = '\0';
    for (i = 0; out[i]; i++)
        if (out[i] == '\n' || out[i] == '\r' || out[i] == ' ')
            out[i] = '\0';
    return out[0] ? 0 : -1;
}

/*
 * Decide whether face authentication is allowed for this user right now.
 * Fails closed: a missing, unreadable or not-root-owned record means the
 * password path is used, so a freshly flashed image never lets the camera
 * stand in for a password nobody has typed yet.
 */
static int policy_allows(pam_handle_t *pamh, const char *user, long max_age)
{
    char path[256];
    char boot_now[64], boot_seen[64], line[64];
    struct stat st;
    long long when;
    time_t now = time(NULL);
    int fd;
    FILE *f;

    if (read_boot_id(boot_now, sizeof(boot_now)) < 0) {
        pam_syslog(pamh, LOG_INFO, "pam_face: no boot_id, refusing face");
        return 0;
    }

    snprintf(path, sizeof(path), "%s/%s.auth", OPDFACE_STATE, user);
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        pam_syslog(pamh, LOG_INFO,
                   "pam_face: %s has no password record, failing closed", user);
        return 0;
    }
    if (fstat(fd, &st) < 0 || st.st_uid != 0 || (st.st_mode & 077) != 0) {
        close(fd);
        pam_syslog(pamh, LOG_INFO,
                   "pam_face: %s.auth is not root-owned 0600, refusing face",
                   user);
        return 0;
    }
    f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return 0;
    }
    if (!fgets(boot_seen, sizeof(boot_seen), f) ||
        !fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);

    boot_seen[strcspn(boot_seen, "\r\n")] = '\0';
    boot_now[strcspn(boot_now, "\r\n")] = '\0';
    if (strcmp(boot_seen, boot_now) != 0) {
        pam_syslog(pamh, LOG_INFO, "pam_face: first unlock of this boot, "
                   "password required for %s", user);
        return 0;
    }

    when = strtoll(line, NULL, 10);
    if (max_age > 0 && (when <= 0 || (long long)now - when > max_age)) {
        pam_syslog(pamh, LOG_INFO, "pam_face: password older than %ld s for "
                   "%s, password required", max_age, user);
        return 0;
    }
    return 1;
}

/*
 * The engine writes exactly one JSON object per line.  Matching a substring
 * would accept any diagnostic text that happens to echo "ok": true, and a
 * single read() may return half a record on a stream socket, so: require a
 * complete line and a real boolean true for the "ok" key.
 */
static int response_ok(const char *resp, size_t len)
{
    const char *p, *end = resp + len;
    unsigned char c;

    if (len == 0 || resp[len - 1] != '\n')
        return 0;
    p = resp;
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    if (p >= end || *p != '{')
        return 0;
    p = strstr(resp, "\"ok\"");
    if (!p)
        return 0;
    p += 4;
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    if (p >= end || *p != ':')
        return 0;
    p++;
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    if ((size_t)(end - p) < 4 || strncmp(p, "true", 4) != 0)
        return 0;
    p += 4;
    if (p == end)
        return 1;
    c = (unsigned char)*p;
    return c == '}' || c == ',' || c == '\r' || c == '\n' || c == ' ' ||
           c == '\t' ? 1 : 0;
}

static int connect_engine(double timeout)
{
    struct sockaddr_un addr;
    struct timeval tv;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    /* Never block an auth stack forever: a wedged engine (V4L2 I/O error) has
     * left the engine silent for minutes, and PAM is waiting synchronously —
     * behind it is a lock screen that would not unlock or even show a
     * password prompt. */
    /* The engine bounds itself at timeout+6 s (camera open + close); give
     * it two more seconds so its own answer arrives instead of a silent
     * timeout here. */
    tv.tv_sec = (time_t)(timeout + 8.0);
    if (tv.tv_sec < 5)
        tv.tv_sec = 5;
    tv.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        close(fd);
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, OPDFACE_SOCKET, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int read_secret(const char *user, char *buf, size_t len)
{
    char path[256];
    int fd;
    ssize_t n;
    snprintf(path, sizeof(path), "%s/%s.secret", OPDFACE_STATE, user);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    return n > 0 ? 0 : -1;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

#define PAM_FACE_EXPORT __attribute__((visibility("default")))

PAM_FACE_EXPORT PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh,
                                                   int flags, int argc,
                                                   const char **argv)
{
    const char *user = NULL;
    const char *opt_user = NULL;
    double timeout = 8.0;
    int debug = 0, liveness = 0, no_policy = 0;
    long max_age = OPDFACE_MAX_AGE;
    char req[512];
    char resp[1024];
    char secret[OPDFACE_SECRET_MAX];
    size_t used = 0;
    int fd, i;
    ssize_t n;

    (void)flags;

    for (i = 0; i < argc; i++) {
        if (strncmp(argv[i], "user=", 5) == 0)
            opt_user = argv[i] + 5;
        else if (strncmp(argv[i], "timeout=", 8) == 0)
            timeout = atof(argv[i] + 8);
        else if (strcmp(argv[i], "debug") == 0)
            debug = 1;
        else if (strcmp(argv[i], "liveness") == 0)
            liveness = 1;
        else if (strcmp(argv[i], "no_liveness") == 0)
            liveness = 0;
        else if (strncmp(argv[i], "max_age=", 8) == 0)
            max_age = strtol(argv[i] + 8, NULL, 10);
        else if (strcmp(argv[i], "no_policy") == 0)
            no_policy = 1;
    }

    if (opt_user && *opt_user) {
        user = opt_user;
    } else if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user) {
        return PAM_IGNORE;
    }

    /* Policy first: when the password is required anyway, do not power up the
     * camera (it costs seconds and, historically, was the one thing that could
     * reset the tablet).  PAM_IGNORE falls through to the password stack. */
    if (!no_policy && !policy_allows(pamh, user, max_age))
        return PAM_IGNORE;

    fd = connect_engine(timeout);
    if (fd < 0) {
        pam_syslog(pamh, LOG_DEBUG, "pam_face: engine unavailable: %m");
        return PAM_IGNORE;
    }

    /* 用户名只允许常见字符，避免把引号塞进 JSON */
    for (i = 0; user[i]; i++) {
        char c = user[i];
        if (!(c == '-' || c == '_' || c == '.' ||
              (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z'))) {
            close(fd);
            return PAM_IGNORE;
        }
    }

    used = (size_t)snprintf(req, sizeof(req),
                            "{\"cmd\":\"verify\",\"user\":\"%s\","
                            "\"timeout\":%.1f,\"liveness\":%s}\n",
                            user, timeout, liveness ? "true" : "false");
    if (write_all(fd, req, used) < 0) {
        close(fd);
        return PAM_IGNORE;
    }
    shutdown(fd, SHUT_WR);

    /* Read one complete line; a stream socket may split the record. */
    used = 0;
    while (used < sizeof(resp) - 1) {
        n = read(fd, resp + used, sizeof(resp) - 1 - used);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        used += (size_t)n;
        if (memchr(resp, '\n', used))
            break;
    }
    close(fd);
    if (used == 0)
        return PAM_IGNORE;
    resp[used] = '\0';

    if (debug)
        pam_syslog(pamh, LOG_DEBUG, "pam_face: engine said %.120s", resp);

    if (!response_ok(resp, used)) {
        pam_syslog(pamh, LOG_INFO, "pam_face: no match for %s", user);
        return PAM_AUTH_ERR;
    }

    if (read_secret(user, secret, sizeof(secret)) < 0) {
        /* 图形界面登记（KDE 的“用户→指纹”）不会收集登录口令；没有口令
         * 时给 AUTHTOK 一个随机占位，sufficient 仍然短路，sudo/锁屏照常，
         * 只是 pam_kwallet5 拿不到真口令、钱包不会自动解锁。 */
        unsigned char raw[24];
        int i;
        if (getrandom(raw, sizeof(raw), 0) != (ssize_t)sizeof(raw)) {
            for (i = 0; i < (int)sizeof(raw); i++)
                raw[i] = (unsigned char)(random() & 0xff);
        }
        for (i = 0; i < (int)sizeof(raw); i++)
            snprintf(secret + i * 2, 3, "%02x", raw[i]);
        pam_syslog(pamh, LOG_INFO,
                   "pam_face: %s has no stored password, using placeholder",
                   user);
        if (pam_set_item(pamh, PAM_AUTHTOK, secret) != PAM_SUCCESS)
            return PAM_IGNORE;
        explicit_bzero(secret, sizeof(secret));
        /* Tell the session hook this unlock used the camera, so it must not
         * refresh the 72-hour password timestamp. */
        pam_putenv(pamh, "OPDFACE_METHOD=face");
        return PAM_SUCCESS;
    }

    if (pam_set_item(pamh, PAM_AUTHTOK, secret) != PAM_SUCCESS) {
        pam_syslog(pamh, LOG_ERR, "pam_face: pam_set_item(PAM_AUTHTOK) failed");
        explicit_bzero(secret, sizeof(secret));
        return PAM_IGNORE;
    }
    explicit_bzero(secret, sizeof(secret));

    pam_putenv(pamh, "OPDFACE_METHOD=face");
    pam_syslog(pamh, LOG_INFO, "pam_face: matched %s", user);
    return PAM_SUCCESS;
}

PAM_FACE_EXPORT PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags,
                                              int argc, const char **argv)
{
    (void)pamh;
    (void)flags;
    (void)argc;
    (void)argv;
    return PAM_SUCCESS;
}

#ifdef PAM_FACE_SELFTEST
/*
 * `make selftest` builds this file as a plain program.  response_ok() is the
 * only place where a wrong answer turns a non-match into a match, so it gets
 * the tests; the policy decisions are covered by the checks in
 * scripts/test-face-policy.sh on the device.
 */
#include <assert.h>

static const struct {
    const char *resp;
    int want;
} cases[] = {
    { "{\"ok\": true}\n", 1 },
    { "{\"ok\":true,\"user\":\"x\"}\n", 1 },
    { "{\"ok\" :  true }\n", 1 },
    { "{\"ok\": false}\n", 0 },
    { "{\"ok\": tru}\n", 0 },
    { "{\"ok\": truex}\n", 0 },
    { "{\"ok\": true}", 0 },          /* record not fully received */
    { "", 0 },
    { "\n", 0 },
    { "pam_face: engine said {\"ok\": true}\n", 0 },
    { "{\"err\": \"camera busy\"}\n", 0 },
};

int main(void)
{
    size_t i;
    int bad = 0;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int got = response_ok(cases[i].resp, strlen(cases[i].resp));
        if (got != cases[i].want) {
            fprintf(stderr, "FAIL case %zu: %.*s -> %d, want %d\n", i,
                    (int)strlen(cases[i].resp) - 1, cases[i].resp, got,
                    cases[i].want);
            bad++;
        }
    }
    printf("pam_face selftest: %zu cases, %d failed\n",
           sizeof(cases) / sizeof(cases[0]), bad);
    return bad ? 1 : 0;
}
#endif

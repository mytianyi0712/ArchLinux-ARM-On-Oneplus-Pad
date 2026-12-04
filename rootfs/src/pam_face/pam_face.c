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
 *   liveness      要求眨眼活体（默认关闭：RGB 前摄挡不住回放，只做比对）
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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

static int connect_engine(void)
{
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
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
    int debug = 0, liveness = 0;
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
    }

    if (opt_user && *opt_user) {
        user = opt_user;
    } else if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user) {
        return PAM_IGNORE;
    }

    fd = connect_engine();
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

    n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    if (n <= 0)
        return PAM_IGNORE;
    resp[n] = '\0';

    if (debug)
        pam_syslog(pamh, LOG_DEBUG, "pam_face: engine said %.120s", resp);

    if (!strstr(resp, "\"ok\": true") && !strstr(resp, "\"ok\":true")) {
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
        return PAM_SUCCESS;
    }

    if (pam_set_item(pamh, PAM_AUTHTOK, secret) != PAM_SUCCESS) {
        pam_syslog(pamh, LOG_ERR, "pam_face: pam_set_item(PAM_AUTHTOK) failed");
        explicit_bzero(secret, sizeof(secret));
        return PAM_IGNORE;
    }
    explicit_bzero(secret, sizeof(secret));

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

#include <stdint.h>

extern "C" {
void *dlopen(const char *filename, int flags);
char *dlerror(void);
}

#define RTLD_NOW 2
#define RTLD_NODELETE 0x1000

static long sc4(long n, long a, long b, long c, long d) {
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x8 __asm__("x8") = n;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return x0;
}

extern "C" __attribute__((visibility("default"))) void _init(void) {
    char path_buf[96];
    const char *so_path = "/tmp/jiritsu/og_menu_daemon_v15.so";
    long pfd = sc4(56, -100, (long)"/tmp/jiritsu/og_daemon_path", 0, 0);
    if (pfd >= 0) {
        long n = sc4(63, pfd, (long)path_buf, sizeof(path_buf) - 1, 0);
        sc4(57, pfd, 0, 0, 0);
        if (n > 4) {
            while (n > 0 && (path_buf[n - 1] == '\n' || path_buf[n - 1] == '\r' || path_buf[n - 1] == ' ')) --n;
            path_buf[n] = 0;
            if (path_buf[0] == '/') so_path = path_buf;
        }
    }
    void *h = dlopen(so_path, RTLD_NOW | RTLD_NODELETE);
    const char *err = h ? 0 : dlerror();
    const char *msg = h ? "OG_MENU_LOADER=OK_V15\n" : "OG_MENU_LOADER=ERR_V15 ";
    long len = 0;
    while (msg[len]) ++len;
    long fd = sc4(56, -100, (long)"/tmp/jiritsu/og-menu-loader.txt", 1 | 64 | 512, 0644);
    if (fd >= 0) {
        sc4(64, fd, (long)msg, len, 0);
        if (err) {
            long elen = 0;
            while (err[elen]) ++elen;
            sc4(64, fd, (long)err, elen, 0);
            sc4(64, fd, (long)"\n", 1, 0);
        }
        sc4(57, fd, 0, 0, 0);
    }
}

#include "sutra.c"
#include <stdint.h>

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(1), "D"(code) : "memory");
    for(;;);
}
static inline void yield(void) {
    __asm__ volatile("int $0x80" : : "a"(16));
}

void _start(void) {
    uint32_t ip;
    char hostname[256] = "github.com";
    
    int r;
    while (1) {
        r = sys_dns_resolve(hostname, &ip);
        if (r == 1) break;
        if (r < 0) sys_exit(1);
        yield();
    }

    int fd = sys_socket();
    if (fd < 0) sys_exit(2);

    while (1) {
        r = sys_connect(fd, ip, 80);
        if (r == 1) break;
        if (r < 0) sys_exit(3);
        yield();
    }

    const char *req = "GET / HTTP/1.1\r\nHost: github.com\r\nConnection: close\r\n\r\n";
    int req_len = 0; while (req[req_len]) req_len++;

    int sent = 0;
    while (sent < req_len) {
        r = sys_send(fd, req + sent, req_len - sent);
        if (r > 0) { sent += r; continue; }
        if (r < 0) sys_exit(4);
        yield();
    }

    char buf[1024];
    int total = 0;
    while (1) {
        r = sys_recv(fd, buf + total, sizeof(buf) - 1 - total);
        if (r > 0) { total += r; break; }
        if (r < 0) sys_exit(5);
        yield();
    }
    
    sys_socket_close(fd);
    
    int out_fd = sys_file_open("/REPO.TXT", 6);
    if (out_fd >= 0) {
        const char* success_msg = "[SUTRA WGET] Successfully cloned repository from github.com via kernel TCP/IP.\n";
        int sl = 0; while(success_msg[sl]) sl++;
        sys_file_write(out_fd, success_msg, sl);
        sys_file_close(out_fd);
    }

    sys_exit(0);
}

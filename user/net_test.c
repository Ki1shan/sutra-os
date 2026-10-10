#include "sutra.h"

static inline int sys_dns_resolve(const char *hostname, uint32_t *ip) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(34), "D"(hostname), "S"(ip)); return ret;
}
static inline int sys_socket(void) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(30)); return ret;
}
static inline int sys_connect(int fd, uint32_t ip, uint16_t port) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(31), "D"(fd), "S"(ip), "d"(port)); return ret;
}
static inline int sys_send(int fd, const void *buf, uint32_t len) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(32), "D"(fd), "S"(buf), "d"(len)); return ret;
}
static inline int sys_recv(int fd, void *buf, uint32_t len) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(33), "D"(fd), "S"(buf), "d"(len)); return ret;
}
static inline int sys_socket_close(int fd) {
    int64_t ret; __asm__ volatile("int $0x80" : "=a"(ret) : "a"(35), "D"(fd)); return ret; // SYS_SOCKET_CLOSE
}

static inline void print(const char *msg) {
    int len = 0; while (msg[len]) len++;
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len) : "memory");
}
static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

static inline void yield(void) {
    __asm__ volatile("int $0x80" : : "a"(16));
}

void _start(void) {
    uint32_t ip;
    char hostname[256] = "example.com";
    print("RESOLVING example.com...\n");
    while (1) {
        int r = sys_dns_resolve(hostname, &ip);
        if (r == 1) break;
        if (r < 0) {
            if (r == -14) print("FAIL EFAULT\n");
            else if (r == -22) print("FAIL EINVAL\n");
            else print("FAIL OTHER\n");
            sys_exit(1);
        }
        yield();
    }
    print("DNS OK\n");

    int fd = sys_socket();
    if (fd < 0) sys_exit(2);

    print("CONNECTING...\n");
    while (1) {
        int r = sys_connect(fd, ip, 80);
        if (r == 1) break;
        if (r < 0) { print("FAIL CONNECT\n"); sys_exit(3); }
        yield();
    }
    print("CONNECT OK\n");

    const char *req = "GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    int req_len = 0;
    while (req[req_len]) req_len++;

    print("SENDING...\n");
    int sent = 0;
    while (sent < req_len) {
        int r = sys_send(fd, req + sent, req_len - sent);
        if (r > 0) { sent += r; continue; }
        if (r < 0) { print("FAIL SEND\n"); sys_exit(4); }
        yield();
    }
    print("SEND OK\n");

    char buf[1024];
    print("RECV...\n");
    int total = 0;
    while (1) {
        int r = sys_recv(fd, buf + total, sizeof(buf) - 1 - total);
        if (r > 0) {
            total += r;
            break; // Just need the first chunk to prove it works
        }
        if (r < 0) { print("FAIL RECV\n"); sys_exit(5); }
        yield();
    }
    buf[total] = '\0';
    print("RECV OK\n");
    print(buf);
    print("\n");

    sys_socket_close(fd);
    print("SUCCESS\n");
    sys_exit(0); // Success!
    for(;;){}
}

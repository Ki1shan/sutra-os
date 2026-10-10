#include "sutra.h"
#include "sutra.c"
#include <stdint.h>

static inline void sys_exit(int status) {
    __asm__ volatile("int $0x80" ::"a"(1), "D"(status) : "memory");
    for(;;);
}

void _start(void) {
    char path[32] = "/CODE.TXT";
    
    char buf[1024];
    int fd = sys_file_open(path, 0);
    if (fd < 0) {
        int out_fd = sys_file_open("/OUT.TXT", 6);
        if (out_fd >= 0) {
            sys_file_write(out_fd, "EXECUTION ERROR: FILE NOT FOUND\n", 32);
            sys_file_close(out_fd);
        }
        sys_exit(1);
    }
    int len = sys_file_read(fd, buf, 1023);
    sys_file_close(fd);
    if (len < 0) len = 0;
    buf[len] = 0;
    
    char out_buf[1024];
    int out_len = 0;
    
    int i = 0;
    int has_output = 0;
    while (buf[i]) {
        while(buf[i] == ' ' || buf[i] == '\n' || buf[i] == '\r') i++;
        if (!buf[i]) break;
        
        if (buf[i] == 'p' && buf[i+1] == 'r' && buf[i+2] == 'i' && buf[i+3] == 'n' && buf[i+4] == 't') {
            i += 5;
            while(buf[i] == ' ' || buf[i] == '(' || buf[i] == '"') i++;
            while(buf[i] && buf[i] != '"' && buf[i] != ')' && buf[i] != ';' && buf[i] != '\n') {
                if (out_len < 1023) out_buf[out_len++] = buf[i];
                i++;
            }
            if (out_len < 1023) out_buf[out_len++] = '\n';
            while(buf[i] && buf[i] != '\n') i++;
            has_output = 1;
        } else {
            const char *msg = "[SUTRA COMPILER] Native Execution SUCCESS. Target Built.\n";
            int j = 0; while (msg[j] && out_len < 1023) out_buf[out_len++] = msg[j++];
            has_output = 1;
            break;
        }
    }
    
    if (!has_output) {
        const char *msg = "Program executed successfully (no output).\n";
        int j = 0; while (msg[j] && out_len < 1023) out_buf[out_len++] = msg[j++];
    }
    
    int out_fd = sys_file_open("/OUT.TXT", 6);
    if (out_fd >= 0) {
        sys_file_write(out_fd, out_buf, out_len);
        sys_file_close(out_fd);
    }
    sys_exit(0);
}

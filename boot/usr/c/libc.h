#ifndef QK_LIBC_H
#define QK_LIBC_H

/* QK 0.2 第五批：用户态最小 libc，只够写程序用，不追求标准库完整 */
typedef unsigned long size_t;
typedef signed char int8_t;
typedef short int16_t;

long sys_write(int fd, const void *buf, size_t len);
long sys_exit(int code);
long sys_read(int fd, void *buf, size_t len);
long sys_open(const char *path, int flags);
long sys_close(int fd);
long sys_unlink(const char *path);
long sys_pipe(int fds[2]);
void *sys_shm(int key, int pages);
long sys_spawn(const char *path, int inherit_fd);
long sys_sendfd(int pipe_fd, int fd);
long sys_recvfd(int pipe_fd);
long sys_register(const char *name, int fd);
long sys_connect(const char *name);
long sys_set_nonblock(int fd, int on);
long sys_net_wake(void);
long sys_net_ring_wait(int ms);
void sys_sleep(int ms);
unsigned long sys_uptime(void);
long sys_surface(int w, int h);
long sys_surface_grab(int tid, void *uva, int cap);
long sys_evt_post(int tid, int kind, int x, int y);
long sys_surface_share(int tid, unsigned long uva);
long sys_surface_list(char *buf, int max);
long sys_screen_map(void *info);
long sys_screen_release(void);
long sys_display(void *info);
long sys_disp_info(void *info);
long sys_mouse_info(void);
long sys_disp_fill(int x, int y, int w, int h, unsigned color);
long sys_disp_copy(int sx, int sy, int dx, int dy, int w, int h);
long sys_disp_flush(int x, int y, int w, int h);
long sys_tasks(char *buf, int max);
long sys_edid_info(void *info);
long sys_modes_info(void *out, int max);
long sys_fs_key(void);
long sys_pci_nic(void *out);
long sys_dev_enum(void *buf, long max);
long sys_dev_claim(long idx);
long sys_dev_irq_open(long idx);
long sys_dev_irq_ack(long idx);
long sys_dev_release(long idx);
long sys_abi_info(void *buf, long max);
long sys_fork(void);
long sys_net_call(void *req);
/* 第二刀：问 tlsd 服务取一页（TLS 在 ring3） */
int tls_fetch(const char *url, char *out, int cap);
long sys_fd_stats(void *buf, long max);
long sys_slab_stats(void *buf, long max);
/* 第三刀：统一校验的账本 / 本任务地址空间的区间表 */
long sys_uva_stats(void *buf, long max);
long sys_mm_info(void *buf, long max);
long sys_exec(const char *path, const char *args);
long sys_mmio_map(unsigned long phys, long len);
void *sys_dma_alloc(int pages, unsigned long *phys);
long sys_kbd_inject(unsigned char sc);
long sys_mouse_inject(int dx, int dy, unsigned btn);
long sys_readdir(char *buf, int max);
long sys_spawn_image(const void *img, unsigned len, const char *args);
long sys_spawn_image2(const void *img, unsigned len, const char *args, const char *name);
long sys_blob(const char *name, void *buf, unsigned max);
/* 环境变量：由 crt0 从栈上的 envp 交过来 */
extern char **__qk_envp;
void __libc_envp(char **envp);
char *getenv(const char *name);

long sys_wait(int tid, int *code);
long sys_wait_nb(int tid, int *code);
long sys_setprio(int tid, int prio);
long sys_futex(int *addr, int op, int val, int ms);
long sys_args(char *buf, int max);
long sys_time(void *t);
long sys_power(int mode);
long sys_pci(char *buf, int max);
long sys_cap_admin(void *out);
long sys_cap_check(long v);
long sys_brk(void *addr);
long sys_klog(char *buf, int max);
void *sys_mmap(unsigned long len, int prot);
long sys_map_at(void *uva, unsigned long len, int prot);
long sys_abi_find(const char *name, int len);
long sys_munmap(void *addr, unsigned long len);
int sys_getuid(void);
int sys_setuid(int uid);
int sys_thread(void (*entry)(void *), void *stack_top, void *arg);
int sys_kill(int tid, int sig);
unsigned long sys_clock(void);
long sys_ahci(void *buf);
long sys_https(const char *url, void *buf, int cap);
long sys_ldev_claim(int id);
long sys_kbd_feed(const void *buf, int len);
long sys_ldev_stats(char *buf, int max);
long sys_mouse_feed(const void *buf, int len);   /* b42：内核代取 https，返回正文字节数 */

int printf(const char *fmt, ...);
int puts(const char *s);
int putchar(int c);
void sys_console_off(void);   /* 窗口管理器自己用：日志只走串口，别往自己的控制台里塞 */

void *malloc(size_t n);
void free(void *p);

size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
char *strcpy(char *d, const char *s);
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);

#endif

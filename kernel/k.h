#ifndef QK_K_H
#define QK_K_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#define QK_VERSION "0.3"
#define QK_CODENAME "Foundation"

/* 第十七批新增：能力 / 时钟 / 电源 / 总线 */
void cap_init(void);

/* serial.c */
void serial_init(void);
void serial_putc(char c);
void serial_write(const char *s);

struct regs;

/* fb.c：只报尺寸和物理范围，一个像素都不画 */
void fb_init(void);
void fb_clear(void);
int fb_ready(void);
int fb_phys_range(uint64_t *start, uint64_t *len);
void fb_get_screen(uint32_t **px, uint64_t *w, uint64_t *h, uint64_t *pitch_px);
int fb_is_ext(void);
int fb_override(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch_bytes);
const uint8_t *fb_edid(uint64_t *len);
int fb_modes(int *out, int max);

/* edid.c：只在引导后解析一次，不碰显示模式 */
struct edid_info {
    int valid;
    int phys_w_mm, phys_h_mm;
    int native_w, native_h;
    int refresh;
    int year, week;
    int hmax_khz, vmin, vmax;
    int product;
    char vendor[4];
    char name[14];
};
void edid_probe(void);
int edid_ppi(void);
const struct edid_info *edid_get(void);

/* disp.c：SVGA II 的 2D 部分（没有硬件时退化成内存拷贝） */
int disp_init(void);
int disp_hw(void);
void disp_fill(int x, int y, int w, int h, uint32_t color);
void disp_copy(int sx, int sy, int dx, int dy, int w, int h);
void disp_flush(int x, int y, int w, int h);
uint32_t disp_reg(uint32_t reg);
void disp_diag(char *buf, int max);

/* mouse.c：AUX 原始字节 -> ring3 驱动 */
void mouse_init(void);
struct pipe *mouse_pipe(void);
int mouse_raw_bytes(void);
int mouse_wheel(void);

/* sched.c */
int sched_on(void);
void sched_boot(void);
int sched_spawn(const char *name, void (*entry)(void));
int sched_spawn_user(const char *name, uint64_t user_entry, uint64_t user_stack,
                     uint64_t cr3);
int sched_spawn_user_hold(const char *name, uint64_t user_entry, uint64_t user_stack,
                          uint64_t cr3, int hold);
void sched_go(int i);
int sched_set_cr3(int i, uint64_t cr3);
uint64_t sched_cr3(int i);
void sched_tick(struct regs *r);
void sched_switch_from(struct regs *r);
void sched_block_from(struct regs *r, uint64_t chan);
void sched_block_timed_from(struct regs *r, uint64_t chan, uint64_t ms);
int sched_timed_out(void);
int sched_futex_state(int tid, int set);
void sched_sleep_from(struct regs *r, uint64_t ms);
int sched_wake(uint64_t chan);
void sched_block_timed(uint64_t chan, uint64_t ms);
int sched_wake_all(void);
int sched_uid(int i);
int sched_set_uid(int i, int uid);
int sched_spawn_thread(const char *name, uint64_t entry, uint64_t stack, uint64_t arg);
int sched_force_exit(int i, int code);
int sched_blocked(int i);
void sched_yield(void);
void sched_sleep(uint64_t ms);
void sched_exit(void) __attribute__((noreturn));
void sched_exit_code_set(int code);
int sched_parent(int i);
int sched_exit_code(int i);
struct regs *sched_frame(int i);
int sched_reap(int i);
uint64_t sched_wait_chan(void);
int sched_set_prio(int i, int p);
int sched_set_args(int i, const char *a);
int sched_set_name(int i, const char *n);
const char *sched_args(int i);
void sched_idle(void) __attribute__((noreturn));
uint64_t sched_switches(void);
uint64_t sched_idle_ticks(void);
int sched_count(void);
int sched_current(void);
const char *sched_name(int i);
int sched_state(int i);
const char *sched_state_name(int st);
extern void switch_to(uint64_t rsp) __attribute__((noreturn));

/* format.c */
void kputc(char c);
void kputs(const char *s);
uint32_t klog_read(char *buf, uint32_t max);
void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, va_list ap);

/* gdt.c */
void gdt_init(void);
void gdt_set_rsp0(uint64_t rsp0);
uint64_t gdt_tss_base(void);
uint64_t gdt_rsp0(void);
uint64_t gdt_ist1(void);

/* idt.c */
struct regs {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector, err;
    uint64_t rip, cs, rflags, rsp, ss;
};

void idt_init(void);
void isr_dispatch(struct regs *r);
void irq_register(int irq, void (*fn)(struct regs *));

/* isr.asm */
extern void tss_load(uint16_t sel);
extern void dfault_trip(uint64_t bad_rsp) __attribute__((noreturn));

/* pmm.c */
void pmm_init(void);
uint64_t pmm_alloc_page(void);
uint64_t pmm_alloc_contig(uint64_t n);
void pmm_free_contig(uint64_t phys, uint64_t n);
void pmm_free_page(uint64_t phys);
uint64_t pmm_free_pages(void);
uint64_t pmm_total_pages(void);
uint64_t pmm_highest_usable(void);
int pmm_kernel_phys(uint64_t *phys, uint64_t *virt);

/* vmm.c */
#define VMM_HEAP_BASE 0xffff900000000000ull
void vmm_init(void);
void vmm_map_kernel(uint64_t virt, uint64_t phys);
uint64_t vmm_new_space(void);
void vmm_map_user_at(uint64_t pml4_phys, uint64_t virt, uint64_t phys);
#define VMM_UP_RW (1ull << 0)
#define VMM_UP_X  (1ull << 1)
#define VMM_UP_NX (1ull << 2)
#define VMM_UP_PCD (1ull << 3)   /* 关缓存：设备寄存器 */
/* ---------- 第十八批：内核自旋锁（单核先上关中断版，多核时换成真自旋） ---------- */
typedef struct {
    volatile int locked;
} spin_t;

#define SPIN_INIT { 0 }

static inline uint64_t irq_save(void) {
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) : : "memory");
    return f;
}

static inline void irq_restore(uint64_t f) {
    if (f & (1ull << 9)) {
        __asm__ volatile("sti" : : : "memory");
    }
}

static inline void spin_lock(spin_t *s) {
    while (__atomic_test_and_set(&s->locked, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&s->locked, __ATOMIC_RELAXED)) {
            __asm__ volatile("pause");
        }
    }
}

static inline void spin_unlock(spin_t *s) {
    __atomic_clear(&s->locked, __ATOMIC_RELEASE);
}

static inline uint64_t spin_lock_irq(spin_t *s) {
    uint64_t f = irq_save();
    spin_lock(s);
    return f;
}

static inline void spin_unlock_irq(spin_t *s, uint64_t f) {
    spin_unlock(s);
    irq_restore(f);
}

/* SMAP 开窗：只有内核真的要碰用户虚拟地址时才用；本内核默认走 hhdm，不碰 */
#define stac() __asm__ volatile("stac" ::: "memory")
#define clac() __asm__ volatile("clac" ::: "memory")

int apic_init(void);
int apic_on(void);
void apic_eoi(void);
int apic_route_irq(int irq);
struct acpi_madt {
    uint64_t lapic;
    uint64_t ioapic;
    uint32_t gsi_base;
    int irq_gsi[16];
    int have_ioapic;
};
int acpi_madt(struct acpi_madt *out);
uint64_t vmm_map_mmio(uint64_t phys, uint64_t len);

void vmm_map_user_flags(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
void vmm_map_user_shared(uint64_t pml4_phys, uint64_t virt, uint64_t phys);
void vmm_map_user_fb(uint64_t pml4_phys, uint64_t virt, uint64_t phys);
void vmm_destroy_space(uint64_t pml4_phys);
uint64_t vmm_user_phys_at(uint64_t pml4_phys, uint64_t virt);
int vmm_copy_from_user(uint64_t pml4_phys, void *dst, uint64_t uva, uint32_t len);
int vmm_copy_to_user(uint64_t pml4_phys, uint64_t uva, const void *src, uint32_t len);
uint64_t vmm_pml4(void);
uint64_t vmm_tables(void);
uint64_t vmm_limit(void);
uint64_t vmm_kvirt(void);
uint64_t vmm_kphys(void);
uint64_t vmm_klen(void);
int vmm_mapped(uint64_t virt);
void vmm_map_user(uint64_t virt, uint64_t phys);
void vmm_unmap_user(uint64_t virt);
uint64_t vmm_unmap_in(uint64_t pml4_phys, uint64_t virt);
uint64_t vmm_user_phys(uint64_t virt);

/* isr.asm stack */
extern char kstack_top[];
extern char kstack_bottom[];

/* proc.c - ring3 + syscall */
void proc_run_user(int probe_priv);
void proc_exit(int code) __attribute__((noreturn));
void proc_kill(const char *why) __attribute__((noreturn));
void syscall_dispatch(struct regs *r);
int proc_spawn_user(const char *name, int slot);
int proc_fork(struct regs *r);
int proc_exec(struct regs *r);
extern void proc_enter(uint64_t rip, uint64_t rsp, uint64_t rflags); /* 会回来，别标 noreturn */
extern void proc_leave(void);

/* ata.c - primary master, LBA28, read only */
#define SCHED_TASKS 32 /* b19：服务 + 程序 + 线程，20 个槽位也紧了 */

#define FS_MAX_FILES 512

/* screen.c：整块屏幕交给 ring3 */
long screen_map(int tid, uint64_t info_uva);
int screen_owner(void);
uint64_t screen_va(void);
uint64_t screen_phys(void);
int screen_pages(void);
void screen_release(int tid);

/* surface.c：给 ring3 的画布 */
int surface_create(int tid, int w, int h);
uint32_t *surface_row(int tid, int y, int *w_out);
int surface_size(int tid, int *w, int *h);
int surface_first(void);
int surface_grab(int caller, int tid, uint64_t uva, int cap, int *info);
int surface_share(int tid, uint64_t uva);
int surface_list(int caller, char *buf, int max);
void surface_drop(int tid);
uint64_t surface_va(void);

/* evt.c：画布浮层把点击投递给画布主人（91/92 号） */
int evt_post(int tid, int kind, int x, int y);
int evt_get(int tid, int *out);
void evt_drop(int tid);

/* init.c：内核只当 init/监管者 */
void init_task(void);
extern const void *g_ramdisk;
extern uint64_t g_ramdisk_len;

/* fsrpc.c：文件服务（ATA + QFS 现在住在 ring3 的 fsd.qe 里） */
int fs_service_start(const void *ramdisk, uint64_t ramdisk_len);
const struct ahci_share *fs_ahci_share(void);
int fs_ready(void);
const char *fs_model(void);
uint32_t fs_sectors(void);
uint32_t fs_used_sectors(void);

/* pipe.c */
struct pipe;
void pipe_init(void);
struct pipe *pipe_create(void);
void pipe_add_reader(struct pipe *p);
void pipe_add_writer(struct pipe *p);
void pipe_close_end(struct pipe *p, int writing);
int pipe_readers(struct pipe *p);
int pipe_read(struct pipe *p, void *dst, uint32_t len);
int pipe_write(struct pipe *p, const void *src, uint32_t len);

/* shm.c */
void shm_init(void);
uint64_t shm_attach(int key, uint32_t pages);

/* file.c */
void kfile_init(void);
int kfile_open(const char *name, int writing);
int kfile_read(int fd, void *dst, uint32_t len);
int kfile_write(int fd, const void *src, uint32_t len);
int kfile_attach_pipe(struct pipe *p, int writing);
int kfile_kind(int fd);
int kfile_set_nonblock(int fd, int on);
int kfile_set_nonblock_task(int tid, int fd, int on);
int kfile_nonblock(int fd);
struct pipe *kfile_pipe(int fd);
void kfile_close_all(int tid);
int kfile_inherit_all(int from_tid, int to_tid);
int kfile_obj_stats(int *objs_used, int *refs_total);
int kfile_send(int pipe_fd, int fd);
int kfile_recv(int pipe_fd);
int kfile_inherit(int fd, int to_tid);
int kfile_register(const char *name, int fd);
int kfile_connect(const char *name);
int kfile_give_pipe(struct pipe *p, int writing, int to_tid);
int kfile_give_pipe_at(struct pipe *p, int writing, int to_tid, int want_fd);
int kfile_close(int fd);
int kfile_unlink(const char *name);
int user_str(uint64_t uva, char *dst, int max);

/* qfs.c */
struct qfs_entry { /* 64 B，和 tools/mkfs_qfs.py 逐字节对齐 */
    char name[40];
    uint32_t start;
    uint32_t size;
    uint32_t flags;
    uint32_t reserved[3];
};
enum { QFS_NONE = 0, QFS_ATA = 1, QFS_MEM = 2 };

int qfs_backend(void);
int qfs_list_names(char *buf, int max); /* b21：给 shell 的 ls 用，静默抄表 */
uint32_t qfs_files(void);
uint32_t qfs_total_sectors(void);

/* heap.c */
void heap_init(void);
void *heap_alloc(size_t size);
void heap_free(void *ptr);
/* QK 0.3：slab（尺寸类 16..2048） */
void slab_init(void);
void *slab_alloc(size_t size);
void slab_free(void *ptr);
int slab_owns(const void *ptr);
void slab_stats(uint64_t *pages, uint64_t *objs, uint64_t *inuse);
int slab_selftest(void);
void *kmalloc(size_t size);
void *kcalloc(size_t n, size_t size);
void kfree(void *ptr);
uint64_t heap_used(void);
uint64_t heap_mapped(void);

/* capability：一个开机随机生成、不可伪造的管理句柄 */
uint64_t cap_admin_value(void);
int cap_admin_allowed(int tid);
int cap_check(uint64_t v);
void stackguard_init(void);
void __stack_chk_fail(void);
uint32_t cap_fs_key(void);
int cap_fs_allowed(int tid);

/* rtc.c / acpi.c / pci.c */
struct rtc_time {
    int year, mon, day, hour, min, sec, wday;
};
int rtc_read(struct rtc_time *t);
void rtc_local(struct rtc_time *t);
int acpi_init(void);
int acpi_power(int poweroff);
int pci_scan(char *buf, int max);
/* 找 AHCI 控制器：返回 ABAR（BAR5）物理基址，0 表示没有 */
uint64_t pci_find_ahci(uint32_t *ports_out);

/* 第二十一批：PCI 配置空间与网卡定位 */
struct pci_dev {
    uint8_t bus, slot, func;
    uint16_t vendor, device;
    uint32_t bar[6];
};
uint32_t pci_cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
int devs_scan(void);
int usb_probe(void);
int devs_count(void);
void pci_cfg_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v);
int pci_find_nic(struct pci_dev *out);

/* QK 0.3 / b123：设备所有权。内核只枚举、只发牌、只投中断，驱动去 ring3 */
void devow_init(void);
int devow_count(void);
unsigned devow_irq_events(void);
unsigned devow_claims(void);
int devow_enum(char *b, int max);      /* 一行一个设备的机器可读表 */
int devow_find(int idx);
int devow_claim(int task, int idx);
int devow_owner(int idx);
void devow_release_task(int task);
int devow_map_ok(int task, uint64_t phys, uint64_t len);
int devow_map_gate(int task, uint64_t phys, uint64_t len);
int devow_release(int task, int idx);
int devow_irq_open(int task, int idx);
int devow_irq_ack(int task, int idx);

/* QK 0.3 第三刀：写时复制 + fork */
int cow_init(void);
uint64_t cow_fork_space(uint64_t parent_pml4);
int cow_break_virt(uint64_t pml4, uint64_t virt);
int cow_private_before_write(uint64_t pml4, uint64_t virt);
int cow_release_page(uint64_t phys);
uint64_t cow_shares(void);
uint64_t cow_breaks(void);
uint64_t cow_copies(void);

/* QK 0.3 第三刀（b127）：mm 区间表与缺页裁决（mm.c） */
struct vma;
struct mm;
struct mm *mm_for(int tid);
struct mm *mm_for_pml4(uint64_t pml4);
int mm_refresh(struct mm *m);
const struct vma *mm_find(struct mm *m, uint64_t va);
int mm_fault(uint64_t pml4, uint64_t cr2, uint64_t err);
void mm_drop(int tid);
int mm_info(char *b, int max);
void mm_boot_report(void);
void mm_report(int tid);

/* QK 0.3 第三刀（b127）：用户指针统一校验（uva.c） */
int uva_check(uint64_t pml4, uint64_t uva, uint32_t len, int write);
int uva_touch(uint64_t pml4, uint64_t uva, int write);
int uva_stats_str(char *b, int max);
int uva_selftest(void);
int vmm_user_pte(uint64_t pml4_phys, uint64_t uva, uint64_t *out);

/* QK 0.3：ABI 表（编号一旦发出去就不再改，只往末尾追加） */
int abi_dump(char *b, int max);
void abi_boot_report(void);
int abi_count(void);
int abi_find(const char *name, int len);

/* 中断线的屏蔽/放开：驱动在 ring3 ack 之后才放开，电平触发不打成一团 */
void irq_mask(int irq);
void irq_unmask(int irq);
int apic_route_irq_mask(int irq, int masked);
int pci_find_rtl(struct pci_dev *out);
int rtl8139_probe(struct pci_dev *d);
int rtl8139_init(struct pci_dev *d);
int rtl8139_send_frame(const void *data, int len);
int rtl8139_recv_frame(uint8_t *out, int max);
const uint8_t *rtl8139_mac(void);
void rtl8139_irq_on(void);
void rtl8139_irq_ack(void);

/* ---------- 第二十一批：网络栈第一段（net.c） ----------
 * 只有链路层到 UDP 这一截：e1000、ARP、IPv4/ICMP、UDP、DHCP、DNS。
 * TCP 不在这里，等这块实机跑通再往上垒。 */
enum { NET_IF_DOWN = 0, NET_IF_UP = 1 };
int net_init(void);
int netirq_install(void);
int netirq_rtl_ready(void);
int netirq_line(void);
unsigned netirq_count(void);
int net_service_start(void);
int net_service_info(unsigned char mac[6], int *link);
int net_service_send(const uint8_t *frame, int len);
int net_service_recv(uint8_t *out, int max);
int net_service_ready(void);
struct qk_netipinfo;
int netring_setup(void);
uint64_t netring_map_user(uint64_t pml4);
int netring_ready(void);
int netring_pop(uint8_t *out, int max);
unsigned netring_pushed(void);
unsigned netring_dropped(void);
int netring_have(void);
uint64_t netring_chan(void);
void netring_note_sleep(void);
void netring_note_wake(int n);
unsigned netring_slept(void);
unsigned netring_woken(void);
unsigned netring_polls(void);
int net_service_arp(const unsigned char ip[4], unsigned char mac[6]);
int net_service_dhcp(struct qk_netipinfo *out);
int net_service_dns(const char *name, unsigned char ip[4]);
int net_service_ping(const unsigned char ip[4], int seq);                       /* 找卡、复位、建环；返回 1 = 就绪 */
int net_ready(void);
/* QK 0.3：给 ring3 的转发入口（netcli.c），74 号系统调用用 */
int net_call_ms(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax, int ms);
/* QK 0.3：把 tlsd.qe 拉起来（tlssvc.c） */
int tls_service_start(void);
int net_wait_ready(int ms);
int net_link_up(void);
void net_get_mac(uint8_t mac[6]);
void net_get_ip(uint8_t ip[4]);
void net_get_mask(uint8_t mask[4]);
void net_get_gw(uint8_t gw[4]);
void net_get_dns(uint8_t dns[4]);
int net_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]);
int net_dhcp(uint32_t timeout_ms);        /* 拿地址；1 = 成功 */
int net_ping(const uint8_t ip[4], int seq, uint32_t timeout_ms);
int net_resolve(const char *name, uint8_t ip[4], uint32_t timeout_ms);
uint64_t net_rx_frames(void);
uint64_t net_tx_frames(void);
void net_pump(void);
int net_ip_send(const uint8_t dip[4], uint8_t proto, const void *pl, int n);
int net_local_nic(void);   /* b60：1/2 = 网卡在内核自带驱动手里，3 = 在 netd 手里 */
void tcp_local_init(void);  /* b60：把内核自带这份 TCP 状态机打开（只在 fallback 下用） */
int tcp_user_bridge(unsigned op, const unsigned char *in, unsigned len,
                    unsigned char *out, int omax, int timeout_ms);  /* b60/b61：74 号的本地落点 */

/* ---------- 第二十二批：TCP（tcp.c） ----------
 * 主动连接、停等发送、按序接收、超时重传。拥塞控制留白。 */
void tcp_input(const uint8_t *src, const uint8_t *tcp, int n);
int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms);
int tcp_send(int idx, const void *buf, int len);
int tcp_recv(int idx, void *buf, int cap, uint32_t timeout_ms);
int tcp_close(int idx);
int tcp_state(int idx);
int tcp_peer_closed(int idx);
void tcp_selftest(void);

/* ---------- 第二十三批：密码学（crypto.c） ---------- */
struct sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    int fill;
};
void crypto_random(uint8_t *out, int n);
void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *data, int n);
void sha256_final(struct sha256 *s, uint8_t out[32]);
void sha256(const void *data, int n, uint8_t out[32]);
void hmac_sha256(const uint8_t *key, int klen, const uint8_t *data, int dlen, uint8_t out[32]);
void hkdf_extract(const uint8_t *salt, int slen, const uint8_t *ikm, int ilen, uint8_t out[32]);
void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *ctx, int clen,
                       uint8_t *out, int olen);
void aes128_expand(const uint8_t key[16], uint8_t rk[176]);
void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]);
void gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                 const uint8_t *in, int n, uint8_t *out);
int gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                const uint8_t *in, int n, uint8_t *out);
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
int crypto_selftest(void);
void sha384(const void *data, int n, uint8_t out[48]);
void sha512(const void *data, int n, uint8_t out[64]);

/* ---------- 第二十四批：公钥验签（pk.c） ----------
 * 只有"验"，没有"签"；大数 2048 位；P-256/P-384 + RSA PKCS#1 v1.5。 */
enum { CURVE_P256 = 1, CURVE_P384 = 2 };
int ecdsa_verify(int curve_id, const uint8_t *pub, int publen, const uint8_t *hash, int hlen,
                 const uint8_t *sig, int siglen);
int rsa_pkcs1_verify(const uint8_t *n, int nlen, const uint8_t *e, int elen, const uint8_t *sig,
                     int siglen, const uint8_t *hash, int hlen, int hash_id);

/* ---------- 第二十四批：X.509（x509.c + roots.c） ---------- */
struct x509_key {
    int kind; /* 1 EC, 2 RSA */
    int curve;
    const uint8_t *pub;
    int publen;
    const uint8_t *n;
    int nlen;
    const uint8_t *e;
    int elen;
};

struct x509_root {
    const uint8_t *der;
    int len;
};

extern const struct x509_root g_roots[];
extern const int g_root_count;
extern const uint8_t g_root_testenv[];
extern const int g_root_testenv_len;

int x509_leaf_key(const uint8_t *der, int len, struct x509_key *k);
int x509_sig_check(const struct x509_key *k, int alg, const uint8_t *msg, int mlen, const uint8_t *sig,
                   int siglen);
void x509_time_selftest(void);
int x509_verify(const uint8_t **ders, const int *lens, int count, const char *host, char *why,
                int whycap, char *cn_out, int cncap);

/* ---------- 第二十三批：TLS 1.3 客户端（tls.c） ----------
 * 只支持 TLS_AES_128_GCM_SHA256 + x25519；不做证书验证（日志里会明说）。 */
int tls_https_get(const char *host, const char *path, char *out, int cap);
void tls_selftest(void);
void net_task(void);                      /* 开机自检线程：DHCP -> ping -> DNS */

/* AHCI 交给 ring3 文件服务的东西：寄存器窗口 + DMA 区的物理地址 */
struct ahci_share {
    uint32_t abar_va;    /* 寄存器窗口的用户虚拟地址，0 = 没有控制器 */
    uint32_t clb_phys;   /* 命令列表，1 KiB 对齐 */
    uint32_t fis_phys;   /* FIS 接收区，256 B 对齐 */
    uint32_t cmdtbl_phys;/* 命令表，128 B 对齐 */
    uint32_t data_phys[4]; /* 4 页数据缓冲，每页 4 KiB */
    uint32_t data_va;
    uint32_t ports;      /* 实现端口位图 */
    uint32_t version;
};

/* elf.c */
int elf_run(const char *name);
void k_env_add(const char *kv);
void k_late_report(void);
int k_selftest(void);
uint64_t user_argv_stack(uint64_t pml4, uint64_t stack_top, const char *name,
                         const char *args, const char *const *env);
int elf_build_space(const char *name, const uint8_t *blob, uint64_t size,
                    uint64_t *pml4_out, uint64_t *entry_out, uint64_t *stack_out);
int elf_load_blob(const char *name, const uint8_t *blob, uint64_t size, uint64_t *pml4_out);
int elf_load_blob_hold(const char *name, const uint8_t *blob, uint64_t size, uint64_t *pml4_out, int hold);
int elf_run_image(const char *name, const uint8_t *img, uint64_t len);
int elf_run_image_named(const char *name, const uint8_t *img, uint64_t len);

/* blobtab.c（生成）：内嵌程序的名字表，内核唯一的"程序从哪来" */
struct kblob {
    const char *name;
    const uint8_t *start;
    const uint8_t *end;
};
extern const struct kblob g_kblobs[];
extern const int g_kblob_count;
const struct kblob *kblob_find(const char *name, uint64_t *len);

/* main.c */
void kmain_main(void) __attribute__((noreturn));
uint64_t hhdm_offset(void);

/* timer.c */
void timer_init(void);
uint64_t timer_ticks(void);

/* keyboard.c：扫描码 -> ring3 驱动 */
void keyboard_init(void);
struct pipe *keyboard_pipe(void);
void kbd_inject_scancode(unsigned char sc);
void ldev_init(void);
void ioport_init(void);
void ioport_grant(int tid, uint16_t lo, uint16_t hi);
void ioport_switch(int tid);
unsigned gdt_iopb_size(void);
void gdt_iopb_export(unsigned char *dst, unsigned n);
void gdt_iopb_load(const unsigned char *src, unsigned n);
struct pipe *ldev_pipe(int id);
int ldev_owner(int id);
void ldev_event(int id);
int ldev_claim(int tid, int id);
void ldev_release_task(int tid);
int ldev_stats(char *b, int max);
void serial_poll(void);

/* panic.c */
void panic(const char *fmt, ...) __attribute__((noreturn));
void panic_regs(const char *why, struct regs *r) __attribute__((noreturn));

/* 用户态按需分页区间：两条线的栈各自往下长，用户堆统一从 0x3000000 往上 */
#define USER_DEMO_STACK_TOP 0x800000ull
#define USER_ELF_STACK_TOP  0x2000000ull
#define USER_STACK_BAND     0x10000ull
#define KBD_CHAN            0x4B4244ull /* "KBD"，键盘等待通道 */
#define USER_MMAP_BASE      0x4000000ull /* b19：匿名映射区，向上长 */
#define USER_MMAP_END       0x8000000ull
#define USER_HEAP_BASE      0x3000000ull
#define USER_HEAP_END       0x3100000ull /* b17：堆放到 1 MiB，缺页按需补 */
/* b150：高地址段。PE 的首选基址（0x140000000 这类）落在这一带，
 * 只能靠 map_at 按地址精确落位，不从低区 mmap 分配器里抢。 */
#define USER_HI_BAND_BASE   0x100000000ull
#define USER_VA_LIMIT       0x8000000000ull /* 512 GiB：再往上是内核半边（PML4[256] 起） */

#endif

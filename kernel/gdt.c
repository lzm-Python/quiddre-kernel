#include "k.h"
#include "io.h"

/*
 * GDT layout (0.2):
 *   0x00 null
 *   0x08 ring0 code
 *   0x10 ring0 data
 *   0x18 TSS (16 bytes, occupies slots 3 and 4)
 *   0x28 ring3 code   -> selector 0x2B with RPL 3
 *   0x30 ring3 data   -> selector 0x33 with RPL 3
 */

struct gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t base_mid;
    uint8_t access;
    uint8_t granularity;
    uint8_t base_high;
} __attribute__((packed));

struct gdt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct tss {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

static struct gdt_entry g_gdt[7];
static struct gdt_ptr g_gdtr;

/* IO 位图必须紧跟在 TSS 后面，TSS 的 limit 得把位图一起盖住，
 * 否则 ring3 的 in/out 一律 #GP。8192 字节刚好覆盖 65536 个端口。 */
struct tss_block {
    struct tss t;
    uint8_t iopb[8192];
};
static struct tss_block g_tb;
#define g_tss (g_tb.t)

/* 只放行 ATA 主通道：0x1F0..0x1F7 命令块、0x3F6..0x3F7 控制块，
 * 其余端口对 ring3 仍然是禁区（键盘 0x60/0x64 不在这里面）。 */
unsigned gdt_iopb_size(void) {
    return (unsigned)sizeof(g_tb.iopb);
}

void gdt_iopb_export(unsigned char *dst, unsigned n) {
    for (unsigned i = 0; i < n && i < sizeof(g_tb.iopb); i++) {
        dst[i] = g_tb.iopb[i];
    }
}

void gdt_iopb_load(const unsigned char *src, unsigned n) {
    for (unsigned i = 0; i < n && i < sizeof(g_tb.iopb); i++) {
        g_tb.iopb[i] = src[i];
    }
}

static void iopb_allow(uint16_t lo, uint16_t hi) {
    for (uint32_t p = lo; p <= hi; p++) {
        g_tb.iopb[p / 8] &= (uint8_t)~(1 << (p % 8));
    }
}

/* interrupt stacks: do not use the stack you are trying to save */
static uint8_t g_stack_df[16384] __attribute__((aligned(16)));
static uint8_t g_stack_nmi[8192] __attribute__((aligned(16)));


extern void gdt_load(void *gdtr);
extern void tss_load(uint16_t sel);

static void set_entry(int i, uint8_t access, uint8_t gran) {
    g_gdt[i].limit_low = 0xFFFF;
    g_gdt[i].base_low = 0;
    g_gdt[i].base_mid = 0;
    g_gdt[i].access = access;
    g_gdt[i].granularity = gran;
    g_gdt[i].base_high = 0;
}

static void set_tss_entry(int i, uint64_t base, uint32_t limit) {
    g_gdt[i].limit_low = (uint16_t)(limit & 0xFFFF);
    g_gdt[i].base_low = (uint16_t)(base & 0xFFFF);
    g_gdt[i].base_mid = (uint8_t)((base >> 16) & 0xFF);
    g_gdt[i].access = 0x89; /* present, type 9: available 64-bit TSS */
    g_gdt[i].granularity = (uint8_t)((limit >> 16) & 0x0F);
    g_gdt[i].base_high = (uint8_t)((base >> 24) & 0xFF);

    uint64_t hi = base >> 32;
    struct gdt_entry *h = &g_gdt[i + 1];
    h->limit_low = (uint16_t)(hi & 0xFFFF);
    h->base_low = (uint16_t)((hi >> 16) & 0xFFFF);
    h->base_mid = (uint8_t)((hi >> 32) & 0xFF);
    h->access = 0;
    h->granularity = 0;
    h->base_high = (uint8_t)((hi >> 40) & 0xFF);
}

void gdt_init(void) {
    set_entry(0, 0x00, 0x00); /* null */
    set_entry(1, 0x9A, 0xAF); /* ring0 code, 64-bit */
    set_entry(2, 0x92, 0xCF); /* ring0 data */
    set_entry(5, 0xFA, 0xAF); /* ring3 code */
    set_entry(6, 0xF2, 0xCF); /* ring3 data */

    for (unsigned i = 0; i < sizeof(g_tb); i++) {
        ((uint8_t *)&g_tb)[i] = 0;
    }
    for (unsigned i = 0; i < sizeof(g_tb.iopb); i++) {
        g_tb.iopb[i] = 0xFF; /* 默认全禁 */
    }
    iopb_allow(0x1F0, 0x1F7);
    iopb_allow(0x3F6, 0x3F7);
    g_tss.iomap_base = (uint16_t)sizeof(struct tss);
    uint64_t df_top = (uint64_t)g_stack_df + sizeof(g_stack_df);
    uint64_t nmi_top = (uint64_t)g_stack_nmi + sizeof(g_stack_nmi);
    uint64_t ktop = (uint64_t)kstack_top;
    g_tss.rsp0 = ktop;
    g_tss.ist1 = df_top;
    g_tss.ist2 = nmi_top;

    set_tss_entry(3, (uint64_t)&g_tb, sizeof(g_tb) - 1);

    g_gdtr.limit = sizeof(g_gdt) - 1;
    g_gdtr.base = (uint64_t)&g_gdt[0];
    gdt_load(&g_gdtr);
    tss_load(0x18);
}

uint64_t gdt_tss_base(void)   { return (uint64_t)&g_tss; }
uint64_t gdt_rsp0(void)       { return g_tss.rsp0; }
uint64_t gdt_ist1(void)       { return g_tss.ist1; }

/* 进用户态前把 rsp0 换到专用栈，回来后换回内核栈：中断不会踩 shell 的帧 */
void gdt_set_rsp0(uint64_t rsp0) {
    g_tss.rsp0 = rsp0;
}

#include "k.h"
#include "io.h"
#include "../include/qknet.h"

/*
 * QK 0.2 第二批：ring3 与系统调用
 *
 * 这一批只做一件事：让 CPU 真的降权到 CPL3 去跑一段代码，跑完还能安安静静
 * 回到 ring0，中间靠 int 0x80 说话。没有进程、没有调度，只有一个固定布局的
 * 用户地址空间：
 *
 *   0x400000  用户代码页（4 KiB，U|W）
 *   0x401000  预留数据页（这批未用）
 *   0x7ff000  用户栈（4 KiB，U|W），rsp 从 0x800000 往下长
 *
 * 用户程序不是编译器编出来的，是这里按字节拼的机器码，只为验证链路：
 *   write(1, msg, len) -> int 0x80, eax=1
 *   exit(0)            -> int 0x80, eax=2
 */

#define USER_CODE       0x400000ull
#define USER_STACK      0x7ff000ull
#define USER_STACK_TOP  0x800000ull
#define MSG_OFFSET      0x800u

static uint8_t g_syscall_stack[16384] __attribute__((aligned(16)));

static uint8_t g_code[4096] __attribute__((aligned(4096)));

/* 注意：这里不能标 noreturn —— 标了编译器会把 call 之后的代码当死代码删掉，
 * proc_leave 靠 ret 回到 call 的下一条，删了就跳进填充字节里。 */
extern void proc_enter(uint64_t rip, uint64_t rsp, uint64_t rflags);
extern void proc_leave(void) __attribute__((noreturn));

static const char g_msg[] =
    "[ring3] hello from CPL3 - this line was printed by a usermode program\n"
    "[ring3] it owns no privilege; the kernel did the actual writing\n"
    "[ring3] syscall path: int 0x80 -> idt gate 0x80 (DPL3) -> rsp0 swap -> C\n";

/* 手搓的机器码：write(1, msg, len) 然后 exit(0) */
static int build_program(uint8_t *p, uint64_t msg_va, uint32_t len, int probe_priv) {
    int i = 0;
    if (probe_priv) {
        p[i++] = 0xFA; /* cli：特权指令，CPL3 执行必然 #GP，用来证明真的降权了 */
    }
    p[i++] = 0xB8; p[i++] = 1; p[i++] = 0; p[i++] = 0; p[i++] = 0; /* mov eax,1 */
    p[i++] = 0xBF; p[i++] = 1; p[i++] = 0; p[i++] = 0; p[i++] = 0; /* mov edi,1 */
    p[i++] = 0x48; p[i++] = 0xBE;                                   /* movabs rsi,msg */
    for (int k = 0; k < 8; k++) {
        p[i++] = (uint8_t)(msg_va >> (8 * k));
    }
    p[i++] = 0xBA;                                                  /* mov edx,len */
    p[i++] = (uint8_t)(len & 0xFF);
    p[i++] = (uint8_t)((len >> 8) & 0xFF);
    p[i++] = (uint8_t)((len >> 16) & 0xFF);
    p[i++] = (uint8_t)((len >> 24) & 0xFF);
    p[i++] = 0xCD; p[i++] = 0x80;                                   /* int 0x80 */
    p[i++] = 0xB8; p[i++] = 2; p[i++] = 0; p[i++] = 0; p[i++] = 0;  /* mov eax,2 */
    p[i++] = 0x31; p[i++] = 0xFF;                                   /* xor edi,edi */
    p[i++] = 0xCD; p[i++] = 0x80;                                   /* int 0x80 */
    p[i++] = 0xEB; p[i++] = 0xFE;                                   /* jmp $ */
    return i;
}

static void zero_page(uint64_t phys) {
    uint8_t *p = (uint8_t *)(phys + hhdm_offset());
    for (int i = 0; i < 4096; i++) {
        p[i] = 0;
    }
}

void proc_run_user(int probe_priv) {
    uint64_t code_phys = pmm_alloc_page();
    uint64_t stack_phys = pmm_alloc_page();
    if (code_phys == 0 || stack_phys == 0) {
        kprintf("[user] out of memory, cannot build address space\n");
        if (code_phys) {
            pmm_free_page(code_phys);
        }
        if (stack_phys) {
            pmm_free_page(stack_phys);
        }
        return;
    }

    zero_page(code_phys);
    zero_page(stack_phys);

    for (unsigned i = 0; i < sizeof(g_code); i++) {
        g_code[i] = 0;
    }
    int n = build_program(g_code, USER_CODE + MSG_OFFSET, (uint32_t)(sizeof(g_msg) - 1), probe_priv);
    for (unsigned i = 0; i < sizeof(g_msg) - 1; i++) {
        g_code[MSG_OFFSET + i] = (uint8_t)g_msg[i];
    }
    uint8_t *dst = (uint8_t *)(code_phys + hhdm_offset());
    for (int i = 0; i < 4096; i++) {
        dst[i] = g_code[i];
    }

    vmm_map_user(USER_CODE, code_phys);
    vmm_map_user(USER_STACK, stack_phys);

    /* 用户态进来的中断落在自己的栈上，不压在 shell 的递归深度上 */
    gdt_set_rsp0((uint64_t)g_syscall_stack + sizeof(g_syscall_stack));

    kprintf("[user] code  %p <- phys %p, %d bytes\n", (void *)USER_CODE, (void *)code_phys, n);
    kprintf("[user] stack %p <- phys %p, top %p\n",
            (void *)USER_STACK, (void *)stack_phys, (void *)USER_STACK_TOP);
    kprintf("[user] rsp0  %p (dedicated syscall stack)\n", (void *)gdt_rsp0());
    kprintf("[user] iretq -> cs=0x2b ss=0x33 rflags=0x202, dropping to CPL3\n");
    if (probe_priv) {
        kprintf("[user] program starts with cli: CPL3 must refuse it\n");
    }

    proc_enter(USER_CODE, USER_STACK_TOP, 0x202);

    /* 只有 exit 系统调用会走到这里，考题是回来以后 ring0 还完整 */
    vmm_unmap_user(USER_CODE);
    vmm_unmap_user(USER_STACK);
    pmm_free_page(code_phys);
    pmm_free_page(stack_phys);
    kprintf("[user] pages unmapped and freed, cr3 untouched: %p\n", (void *)read_cr3());
}

/* 调度器起来以后，用户程序不再是"借 ring0 跑一趟"，而是真任务：
 * 退出和被杀都交给 sched_exit，换栈离开，不会回到任何内核调用点。 */
void proc_kill(const char *why) {
    kprintf("\n[user] killed: %s\n", why);
    devow_release_task(sched_current()); /* 崩掉的驱动把设备放回去，别占着 */
    kfile_close_all(sched_current());
    mm_drop(sched_current());            /* 区间表跟着任务一起清掉 */
    if (sched_on()) {
        sched_exit();
    }
    gdt_set_rsp0((uint64_t)kstack_top);
    proc_leave();
}

void proc_exit(int code) {
    kprintf("[user] %s exit(%d)\n", sched_name(sched_current()), code);
    devow_release_task(sched_current()); /* 驱动进程走了，设备回到自由池 */
    kfile_close_all(sched_current()); /* 句柄、管道引用都在这里还掉 */
    mm_drop(sched_current());
    sched_exit_code_set(code);
    if (sched_on()) {
        sched_exit();
    }
    gdt_set_rsp0((uint64_t)kstack_top);
    proc_leave();
}

/* ---------- QK 0.3 第三刀：exec ---------- */

static int ustr_len(const char *s) {
    int n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

/* 在新栈顶摆一份 System V 形状的现场：argc / argv[] / envp[]。
 * crt0 现在只 call main，还不会读它；布局先按标准摆好，回头把 crt0
 * 换成从 rsp 取 argc 就能直接用，用户程序那边一行都不用改。 */
/* exec(path, args)：不新建任务，原地把这号的地址空间整个换掉。
 * 句柄表、uid、父任务、优先级都不动——父进程那边看到的是同一个 pid。
 * 失败时一根手指都不动，老地址空间照旧跑；成功时返回的已经不是原来那条栈了。 */
int proc_exec(struct regs *r) {
    int me = sched_current();
    if (me < 0) {
        return -1;
    }
    char name[40];
    char args[64];
    if (user_str(r->rdi, name, sizeof(name)) <= 0) {
        return -2;
    }
    args[0] = 0;
    if (r->rsi) {
        user_str(r->rsi, args, sizeof(args));
    }
    uint64_t len = 0;
    const struct kblob *b = kblob_find(name, &len);
    if (!b) {
        kprintf("[exec] 没有 %s 这个内置程序\n", name);
        return -3;
    }
    uint64_t pml4 = 0, entry = 0, stack = 0;
    if (elf_build_space(b->name, b->start, len, &pml4, &entry, &stack) < 0) {
        return -4;
    }
    uint64_t sp = user_argv_stack(pml4, stack, b->name, args, 0);
    if (!sp) {
        vmm_destroy_space(pml4);
        return -5;
    }
    uint64_t old = read_cr3();
    /* 换空间：先把新 CR3 落下去，调度器那张表也记上，最后才拆旧的——
     * 拆的时候已经在新的地址空间里跑了，旧页表怎么收都不影响当前栈。 */
    write_cr3(pml4);
    sched_set_cr3(me, pml4);
    sched_set_args(me, args);
    sched_set_name(me, b->name);
    mm_drop(me);
    if (old && old != vmm_pml4()) {
        vmm_destroy_space(old);
    }
    /* 现场：从 ELF 入口起跑，通用寄存器全清（别把老程序的值漏给新程序），
     * rsp 指到刚才摆的 argc / argv / envp。 */
    r->rax = 0;
    r->rbx = 0;
    r->rcx = 0;
    r->rdx = 0;
    r->rsi = 0;
    r->rdi = 0;
    r->rbp = 0;
    r->r8 = 0;
    r->r9 = 0;
    r->r10 = 0;
    r->r11 = 0;
    r->r12 = 0;
    r->r13 = 0;
    r->r14 = 0;
    r->r15 = 0;
    r->rip = entry;
    r->rsp = sp;
    mm_report(me);
    kprintf("[exec] 任务 %d 原地换成 %s（args \"%s\"），旧空间 %p 已还\n", me, b->name, args,
            (void *)old);
    return 0;
}

/* QK 0.3：fork。内存不整页复制，只把页表重建一份、叶子页共享后打 COW；
 * 子进程从同一个返回点出来，拿到 0，父进程拿到子任务号。 */
int proc_fork(struct regs *r) {
    int me = sched_current();
    if (me < 0) {
        return -1;
    }
    uint64_t child_space = cow_fork_space(read_cr3());
    if (!child_space) {
        return -2;
    }
    int slot = sched_spawn_user_hold("forked", r->rip, r->rsp, child_space, 1);
    if (slot < 0) {
        vmm_destroy_space(child_space);
        return -3;
    }
    struct regs *cr = sched_frame(slot);
    if (!cr) {
        vmm_destroy_space(child_space);
        return -4;
    }
    uint8_t *d = (uint8_t *)cr;
    const uint8_t *s = (const uint8_t *)r;
    for (unsigned i = 0; i < sizeof(struct regs); i++) {
        d[i] = s[i];
    }
    cr->rax = 0; /* 子进程里 fork 返回 0 */

    sched_set_uid(slot, sched_uid(me));
    int nfd = kfile_inherit_all(me, slot);
    sched_go(slot);
    kprintf("[fork] %d -> %d，页表共享 %lu 页，管道句柄 %d 个\n",
            me, slot, (unsigned long)cow_shares(), nfd);
    return slot;
}

/* 调度模式下的用户任务：每个 slot 一个 4 MiB 的地址窗口
 *   代码 = base, 消息 = base+0x800, 栈 = base+0x3ff000, rsp 从 base+0x400000 往下 */
int proc_spawn_user(const char *name, int slot) {
    uint64_t base = USER_CODE + (uint64_t)slot * 0x400000ull;
    uint64_t code_va = base;
    uint64_t stack_va = base + 0x3ff000ull;
    uint64_t stack_top = stack_va + 0x1000ull;

    uint64_t code_phys = pmm_alloc_page();
    uint64_t stack_phys = pmm_alloc_page();
    if (code_phys == 0 || stack_phys == 0) {
        kprintf("[user] out of memory, cannot build address space for %s\n", name);
        if (code_phys) { pmm_free_page(code_phys); }
        if (stack_phys) { pmm_free_page(stack_phys); }
        return -1;
    }
    zero_page(code_phys);
    zero_page(stack_phys);

    uint8_t *dst = (uint8_t *)(code_phys + hhdm_offset());
    for (unsigned i = 0; i < sizeof(g_code); i++) {
        g_code[i] = 0;
    }
    int n = build_program(g_code, code_va + MSG_OFFSET, (uint32_t)(sizeof(g_msg) - 1), 0);
    for (unsigned i = 0; i < sizeof(g_msg) - 1; i++) {
        g_code[MSG_OFFSET + i] = (uint8_t)g_msg[i];
    }
    for (int i = 0; i < 4096; i++) {
        dst[i] = g_code[i];
    }
    for (int i = 0; i < 4096; i++) {
        ((uint8_t *)(stack_phys + hhdm_offset()))[i] = 0;
    }

    vmm_map_user(code_va, code_phys);
    vmm_map_user(stack_va, stack_phys);

    kprintf("[user] %s: code %p <- phys %p, %d bytes\n", name, (void *)code_va, (void *)code_phys, n);
    kprintf("[user] %s: stack %p <- phys %p, top %p\n", name, (void *)stack_va, (void *)stack_phys, (void *)stack_top);

    int t = sched_spawn_user(name, code_va, stack_top, 0);
    if (t < 0) {
        kprintf("[user] no free task slot for %s\n", name);
        return -1;
    }
    kprintf("[user] %s: task %d queued, cs=0x2b ss=0x33\n", name, t);
    return t;
}

/* 从当前任务的地址空间拷 len 字节到内核缓冲 */
static int user_mem(uint64_t uva, void *dst, uint32_t len) {
    uint64_t cr3 = read_cr3();
    if (uva_check(cr3, uva, len, 0) < 0) {
        return -1;
    }
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < len; i++) {
        uint64_t pa = vmm_user_phys_at(cr3, uva + i);
        if (pa == 0) {
            return -1;
        }
        d[i] = *(const uint8_t *)(pa + hhdm_offset());
    }
    return 0;
}

static int user_mem_out(uint64_t uva, const void *src, uint32_t len) {
    uint64_t cr3 = read_cr3();
    if (uva_check(cr3, uva, len, 1) < 0) {
        return -1;
    }
    /* 1.9.9：先把目标页私有化再写。不这么做的话：内核写的是物理页旧副本，
     * 用户态下一次写这一页会触发 CoW 分裂，之后用户看到的就是新页，内核写的
     * 东西再也读不到了 —— 表现就是"第一次系统调用能写进去，第二次就没了"。 */
    cow_private_before_write(cr3, uva & ~0xFFFull);
    cow_private_before_write(cr3, (uva + len - 1) & ~0xFFFull);
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        uint64_t pa = vmm_user_phys_at(cr3, uva + i);
        if (pa == 0) {
            return -1;
        }
        *(uint8_t *)(pa + hhdm_offset()) = s[i];
    }
    return 0;
}

/* 系统调用里睡一觉：把返回地址退回 int 0x80 那条指令，让出 CPU。
 * 被调度回来时用户态会重新执行这条 int 0x80，等于"再调一次"，内核这边不用
 * 保存任何中间状态。 */
static void block_retry(struct regs *r, uint64_t chan) {
    r->rip -= 2;             /* CD 80：回来时用户态重发这次系统调用 */
    sched_block_from(r, chan); /* 进阻塞态，不在可运行集合里空转 */
}

/* b60：DMA 槽位记账表（32 槽 = 64 MiB 用户 VA 窗口，每槽 2 MiB） */
struct dma_slot {
    int used;
    int pages;
    uint64_t phys;
    uint64_t va;
};
static struct dma_slot g_dma[32];

void syscall_dispatch(struct regs *r) {
    switch (r->rax) {
    case 0: { /* read(fd, buf, len)：fd 0 是键盘，fd>=3 是文件或管道 */
        int fd = (int)r->rdi;
        uint64_t len = r->rdx;
        if (len > 4096) {
            len = 4096;
        }
        if (len == 0) {
            r->rax = 0;
            return;
        }
        if (fd == 0) {
            /* 键盘是 ring3 的 kbdsvc.qe 管的，内核不给任何任务开 fd 0 */
            r->rax = (uint64_t)-38;
            return;
        }
        if (fd < 3) {
            r->rax = 0;
            return;
        }
        uint8_t *tmp = (uint8_t *)kmalloc(len ? len : 1);
        if (!tmp) {
            r->rax = (uint64_t)-1;
            return;
        }
        int is_pipe = kfile_kind(fd) == 1;
        int got = kfile_read(fd, tmp, (uint32_t)len);
        if (is_pipe && got == 0) {
            if (kfile_nonblock(fd)) {
                kfree(tmp);
                r->rax = 0; /* 非阻塞：没数据就直说 */
                return;
            }
            /* 暂时没数据：挂到这条管道的等待队列上，有写入时被叫醒 */
            kfree(tmp);
            block_retry(r, (uint64_t)kfile_pipe(fd));
            return;
        }
        if (got > 0 && user_mem_out(r->rsi, tmp, (uint32_t)got) != 0) {
            got = -1;
        }
        if (got < 0) {
            got = 0; /* 管道 EOF 对用户就是 0 字节 */
        }
        kfree(tmp);
        r->rax = (uint64_t)(int64_t)got;
        return;
    }
    case 3: { /* open(path, flags)：flags 1 = 写(建/截) */
        char name[40];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        r->rax = (uint64_t)(int64_t)kfile_open(name, (int)(r->rsi & 1));
        return;
    }
    case 4: /* close(fd) */
        r->rax = (uint64_t)(int64_t)kfile_close((int)r->rdi);
        return;
    case 5: { /* unlink(path) */
        char name[40];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        r->rax = (uint64_t)(int64_t)kfile_unlink(name);
        return;
    }
    case 1: { /* write(fd, buf, len)：fd 1/2 是控制台，>=3 是文件 */
        uint64_t len = r->rdx;
        if (r->rdi >= 3) {
            if (len > 4096) {
                len = 4096;
            }
            uint8_t *tmp = (uint8_t *)kmalloc(len ? len : 1);
            if (!tmp) {
                r->rax = (uint64_t)-1;
                return;
            }
            int is_pipe = kfile_kind((int)r->rdi) == 2;
            int rc = user_mem(r->rsi, tmp, (uint32_t)len);
            if (rc == 0) {
                rc = kfile_write((int)r->rdi, tmp, (uint32_t)len);
            }
            /* 长度 0 的写不该睡：pipe_write 对 0 字节也返回 0，
               以前这里一律当成"缓冲满"去睡，结果空行写入把进程永久挂住。 */
            if (is_pipe && rc == 0 && len > 0) {
                /* 缓冲满了：等读端腾出空间 */
                kfree(tmp);
                block_retry(r, (uint64_t)kfile_pipe((int)r->rdi));
                return;
            }
            kfree(tmp);
            r->rax = (uint64_t)(int64_t)rc;
            return;
        }
        if (len > 512) {
            len = 512;
        }
        uint64_t done = 0;
        while (done < len) {
            /* 每任务独立地址空间：按当前 CR3 翻译，不能用内核 PML4 */
            uint64_t pa = vmm_user_phys_at(read_cr3(), r->rsi + done);
            if (pa == 0) {
                kprintf("[syscall] write: bad user pointer %p\n", (void *)(r->rsi + done));
                r->rax = (uint64_t)-1;
                return;
            }
            char ch = *(const char *)(pa + hhdm_offset());
            kputc(ch); /* fb_putc 在图形模式下会自己转到 Console 窗口里，这里不要重复 */
            done++;
        }
        r->rax = done;
        return;
    }
    case 6: { /* pipe(int fds[2]) */
        struct pipe *p = pipe_create();
        if (!p) {
            r->rax = (uint64_t)-1;
            return;
        }
        int rf = kfile_attach_pipe(p, 0);
        int wf = kfile_attach_pipe(p, 1);
        if (rf < 0 || wf < 0) {
            pipe_close_end(p, 0);
            pipe_close_end(p, 1);
            r->rax = (uint64_t)-1;
            return;
        }
        int pair[2];
        pair[0] = rf;
        pair[1] = wf;
        if (user_mem_out(r->rdi, pair, sizeof(pair)) != 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        kprintf("[ipc] pipe created: read fd=%d write fd=%d\n", rf, wf);
        r->rax = 0;
        return;
    }
    case 7: { /* shm(key, pages) -> 用户地址 */
        uint64_t va = shm_attach((int)r->rdi, (uint32_t)r->rsi);
        r->rax = va;
        return;
    }
    case 8: { /* spawn(path, inherit_fd) -> 任务号；inherit_fd 落在子进程 fd 3 */
        char name[40];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        int fd = (int)r->rsi;
        int t = elf_run(name);
        if (t >= 0 && fd >= 3) {
            kfile_inherit(fd, t);
        }
        kprintf("[ipc] spawn %s -> task %d (inherit fd %d)\n", name, t, fd);
        r->rax = (uint64_t)(int64_t)t;
        return;
    }
    case 15: /* surface(w, h)：把一块像素内存映射到 0x7000000 */
        r->rax = (uint64_t)(int64_t)surface_create((int)sched_current(), (int)r->rdi, (int)r->rsi);
        return;
    case 21: { /* display(&{w,h})：给用户态驱动一个屏幕尺寸，它自己夹边界 */
        uint64_t pml4 = sched_cr3((int)sched_current());
        uint32_t *px = 0;
        uint64_t w = 0, h = 0, pitch = 0;
        fb_get_screen(&px, &w, &h, &pitch);
        int wh[2];
        wh[0] = (int)w;
        wh[1] = (int)h;
        if (!pml4 || vmm_copy_to_user(pml4, r->rdi, wh, (uint32_t)sizeof(wh)) < 0) {
            r->rax = (uint64_t)(int64_t)-1;
            return;
        }
        r->rax = 0;
        return;
    }
    case 22: { /* tasks(buf, max)：一行一个任务，给界面画任务表 */
        int max = (int)r->rsi;
        if (max <= 0 || max > 2048) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (!pml4) {
            r->rax = (uint64_t)(int64_t)-1;
            return;
        }
        char tmp[2048];
        int n = 0;
        for (int i = 0; i < SCHED_TASKS; i++) {
            int st = sched_state(i);
            if (st == 0) {
                continue;
            }
            const char *nm = sched_name(i);
            const char *sn = sched_state_name(st);
            if (n > 1900) {
                break;
            }
            tmp[n++] = (char)('0' + i % 10);
            tmp[n++] = ' ';
            for (int k = 0; nm[k] && k < 16 && n < 2000; k++) {
                tmp[n++] = nm[k];
            }
            tmp[n++] = ' ';
            for (int k = 0; sn[k] && n < 2020; k++) {
                tmp[n++] = sn[k];
            }
            tmp[n++] = '\n';
        }
        if (n > max) {
            n = max;
        }
        if (vmm_copy_to_user(pml4, r->rdi, tmp, (uint32_t)n) < 0) {
            r->rax = (uint64_t)(int64_t)-12;
            return;
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 18: /* 旧的文件系统调用已废除：文件由 ring3 的 fsd.qe 通过 fs.req/fs.rep 服务提供 */
    case 19:
    case 20:
        r->rax = (uint64_t)(int64_t)-38; /* ENOSYS：内核不再代读文件 */
        return;
    case 16: /* screen_map(info)：帧缓冲整段映射到 0x8000000 */
        r->rax = (uint64_t)screen_map((int)sched_current(), r->rdi);
        return;
    case 17: /* screen_release() */
        screen_release((int)sched_current());
        r->rax = 0;
        return;
    case 13: /* set_nonblock(fd, on) */
        r->rax = (uint64_t)(int64_t)kfile_set_nonblock((int)r->rdi, (int)r->rsi);
        return;
    case 14: /* sleep(ms) */
        r->rax = 0;
        sched_sleep_from(r, r->rdi);
        return;
    case 11: { /* svc_register(name, fd)：把端点挂到名字上 */
        char name[24];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        r->rax = (uint64_t)(int64_t)kfile_register(name, (int)r->rsi);
        return;
    }
    case 12: { /* svc_connect(name) -> fd */
        char name[24];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        r->rax = (uint64_t)(int64_t)kfile_connect(name);
        return;
    }
    case 9: { /* sendfd(pipe_write_fd, fd)：把句柄塞给对面 */
        r->rax = (uint64_t)(int64_t)kfile_send((int)r->rdi, (int)r->rsi);
        return;
    }
    case 10: { /* recvfd(pipe_read_fd)：取对面的句柄，没有就阻塞 */
        int fd = kfile_recv((int)r->rdi);
        if (fd == -1) {
            /* b153：非阻塞的管道上"没有待收句柄"要能立刻说没有。服务端每轮先探一次
             * 有没有客户端送来的答复端，屏在这里会把整条服务循环卡住。 */
            if (kfile_nonblock((int)r->rdi)) {
                r->rax = (uint64_t)(int64_t)-11;
                return;
            }
            block_retry(r, (uint64_t)kfile_pipe((int)r->rdi));
            return;
        }
        r->rax = (uint64_t)(int64_t)fd;
        return;
    }
    case 2: /* exit(code) */
        proc_exit((int)r->rdi);
        return;

    case 23: { /* spawn_image(img, len, args)：从一块用户缓冲区装程序（wm 从 fsd 读到镜像后用它） */
        uint64_t src = r->rdi;
        uint64_t len = r->rsi;
        if (len == 0 || len > 4ull * 1024 * 1024) {
            r->rax = (uint64_t)(int64_t)-22; /* EINVAL */
            return;
        }
        char args[64];
        args[0] = 0;
        if (r->rdx) {
            user_str(r->rdx, args, sizeof(args));
        }
        uint8_t *img = (uint8_t *)kmalloc((size_t)len);
        if (!img) {
            r->rax = (uint64_t)(int64_t)-12;
            return;
        }
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (!pml4 || vmm_copy_from_user(pml4, img, src, (uint32_t)len) < 0) {
            kfree(img);
            r->rax = (uint64_t)(int64_t)-14;
            return;
        }
        /* b129：第四个参数（rcx）是程序名，给了就用它当任务名和 argv[0] */
        char pname[40];
        pname[0] = 0;
        if (r->r10) {
            user_str(r->r10, pname, sizeof(pname));
        }
        int t = elf_run_image_named(pname[0] ? pname : "image", img, len);
        kfree(img);
        if (t >= 0) {
            sched_set_args(t, args);
        }
        kprintf("[ipc] spawn_image %lu bytes -> task %d\n", (unsigned long)len, t);
        r->rax = (uint64_t)(int64_t)t;
        return;
    }
    case 24: { /* wait(tid, &code)：等子进程死透，收尸并拿退出码；tid<0 等任意一个 */
        int want = (int)r->rdi;
        int me = (int)sched_current();
        for (int i = 0; i < SCHED_TASKS; i++) {
            if (i == me || sched_state(i) != 4) {
                continue; /* 4 = T_DEAD */
            }
            if (sched_parent(i) != me) {
                continue;
            }
            if (want >= 0 && want != i) {
                continue;
            }
            int code = sched_exit_code(i);
            if (r->rsi) {
                int tmp = code;
                uint64_t pml4 = sched_cr3(me);
                vmm_copy_to_user(pml4, r->rsi, &tmp, (uint32_t)sizeof(tmp));
            }
            sched_reap(i);
            kprintf("[wait] me %d 收到任务 %d，退出码 %d（state %d parent %d）\n", me, i, code,
                    sched_state(i), sched_parent(i));
            r->rax = (uint64_t)(((uint64_t)i << 8) | (uint64_t)(code & 0xFF));
            return;
        }
        if (r->rdx) { /* 非阻塞：没得收就直接说没有 */
            r->rax = (uint64_t)(int64_t)-11;
            return;
        }
        /* 没死透就睡在这个通道上，由 sched_exit 叫醒。这里必须跟 read/write
         * 一样把返回地址退回 int 0x80：醒来重新扫一遍死任务表，而不是返回
         * -11 让用户自己轮询。少了这一句，挂起后恢复的那一帧里 rax 还是
         * 系统调用号（24），用户会把 24 当成任务号——以前就是这么错的。 */
        /* 只认直接子进程：给一个不是自己孩子的号，不管死的活的都直接
         * 回 -10 ECHILD。以前只看表里有没有死透的，活着的非子进程会一直干等。 */
        if (want >= 0 && sched_parent(want) != me) {
            r->rax = (uint64_t)(int64_t)-10;
            return;
        }
        r->rip -= 2;
        sched_block_from(r, sched_wait_chan());
        r->rax = (uint64_t)(int64_t)-11; /* 走不到这儿，保险 */
        return;
    }
    case 44: { /* blob(name, buf, max)：把内核里内嵌的程序映像抄给用户，返回字节数
                 * 盘不可用（AHCI 没驱动、光盘只读就别指望）时，外壳靠它照样双击启动程序 */
        char name[40];
        if (user_str(r->rdi, name, sizeof(name)) <= 0) {
            r->rax = (uint64_t)(int64_t)-1;
            return;
        }
        uint64_t len = 0;
        const struct kblob *b = kblob_find(name, &len);
        if (!b || len == 0) {
            r->rax = (uint64_t)(int64_t)-2; /* ENOENT */
            return;
        }
        if (len > (uint64_t)r->rdx) {
            r->rax = (uint64_t)(int64_t)-27; /* EFBIG */
            return;
        }
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (!pml4 || vmm_copy_to_user(pml4, r->rsi, b->start, (uint32_t)len) < 0) {
            r->rax = (uint64_t)(int64_t)-14;
            return;
        }
        r->rax = len;
        return;
    }

    case 25: { /* setprio(tid, prio)：tid<=0 就是自己；动别人要管理能力 */
        int me = sched_current();
        int tid = (int)r->rdi;
        if (tid <= 0) {
            tid = me;
        }
        if (tid != me && !cap_admin_allowed(me)) {
            r->rax = (uint64_t)(int64_t)-1; /* EPERM */
            return;
        }
        r->rax = (uint64_t)(int64_t)sched_set_prio(tid, (int)r->rsi);
        return;
    }
    case 26: { /* futex(addr, op, val, ms)：op 0 睡，op 1 叫 */
        int me0 = (int)sched_current();
        int pend = sched_futex_state(me0, -1);
        if (pend == 2) { /* 上一次阻塞被叫醒，重试到这儿直接给结果 */
            sched_futex_state(me0, 0);
            r->rax = 0;
            return;
        }
        if (pend == 3) { /* 上一次是超时 */
            sched_futex_state(me0, 0);
            r->rax = (uint64_t)(int64_t)-11;
            return;
        }
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (!pml4) {
            r->rax = (uint64_t)(int64_t)-1;
            return;
        }
        uint64_t chan = 0xF0000000ull ^ ((r->rdi & 0xFFFFFFull) >> 2) ^ ((pml4 & 0xFFFFF) << 12);
        int op = (int)r->rsi;
        if (op == 0) {
            int cur = 0;
            if (vmm_copy_from_user(pml4, &cur, r->rdi, 4) < 0) {
                r->rax = (uint64_t)(int64_t)-14;
                return;
            }
            if (cur != (int)r->rdx) {
                r->rax = 0; /* 值变了，说明别人已经处理过 */
                return;
            }
            uint64_t ms = r->r10;
            sched_futex_state(me0, 1);
            r->rip -= 2; /* 和 pipe 读一样：醒过来重发这次调用，再拿结果 */
            sched_block_timed_from(r, chan, ms);
            return;
        }
        r->rax = (uint64_t)sched_wake(chan);
        return;
    }
    case 27: { /* args(buf, max)：spawn_image 带进来的一行参数 */
        uint64_t pml4 = sched_cr3((int)sched_current());
        const char *a = sched_args((int)sched_current());
        int n = 0;
        while (a[n]) {
            n++;
        }
        int max = (int)r->rsi;
        if (max > 0 && n >= max) {
            n = max - 1;
        }
        if (n > 0 && pml4) {
            vmm_copy_to_user(pml4, r->rdi, a, (uint32_t)n);
        }
        if (pml4) {
            char z = 0;
            vmm_copy_to_user(pml4, r->rdi + (uint64_t)n, &z, 1);
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 28: { /* time(&rtc)：从 CMOS 拿真实时间，按东八区换算成本地时间 */
        struct rtc_time t;
        if (!rtc_read(&t)) {
            r->rax = (uint64_t)(int64_t)-1;
            return;
        }
        int v[7];
        rtc_local(&t);
        v[0] = t.year; v[1] = t.mon; v[2] = t.day;
        v[3] = t.hour; v[4] = t.min; v[5] = t.sec; v[6] = t.wday;
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (!pml4 || vmm_copy_to_user(pml4, r->rdi, v, (uint32_t)sizeof(v)) < 0) {
            r->rax = (uint64_t)(int64_t)-14;
            return;
        }
        r->rax = 0;
        return;
    }
    case 29: { /* power(0=关机, 1=重启)：只让界面/监管进程动 */
        int me = (int)sched_current();
        const char *nm = sched_name(me);
        int ok = 0;
        if (nm[0] == 'w' && nm[1] == 'm') { ok = 1; }
        if (nm[0] == 'i' && nm[1] == 'n') { ok = 1; }
        /* b132：自检开关打开时，桌面跑完自检可以自己关机，宿主机不用守窗口 */
        if (k_selftest() && nm[0] == 'd' && nm[1] == 's' && nm[2] == 'k') { ok = 1; }
        if (!ok) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        kprintf("[acpi] power request %d from task %d\n", (int)r->rdi, me);
        acpi_power((int)r->rdi);
        r->rax = (uint64_t)(int64_t)-1; /* 真关机的话不会回到这儿 */
        return;
    }
    case 30: { /* pci(buf, max)：列 PCI 设备，一行一个 */
        int max = (int)r->rsi;
        if (max <= 0 || max > 4096) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        char *tmp = (char *)kmalloc((size_t)max);
        if (!tmp) {
            r->rax = (uint64_t)(int64_t)-12;
            return;
        }
        int n = pci_scan(tmp, max);
        uint64_t pml4 = sched_cr3((int)sched_current());
        if (n > 0 && pml4) {
            vmm_copy_to_user(pml4, r->rdi, tmp, (uint32_t)n);
        }
        kfree(tmp);
        r->rax = (uint64_t)n;
        return;
    }
    case 31: { /* cap_admin(&v)：把管理能力交给界面（值不打印、不可伪造） */
        uint64_t pml4 = sched_cr3((int)sched_current());
        uint64_t v = cap_admin_value();
        if (!cap_admin_allowed((int)sched_current())) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        if (!pml4 || vmm_copy_to_user(pml4, r->rdi, &v, 8) < 0) {
            r->rax = (uint64_t)(int64_t)-14;
            return;
        }
        r->rax = 0;
        return;
    }
    case 32: { /* cap_check(v)：给 fsd 这类服务核验能力用 */
        r->rax = (uint64_t)cap_check(r->rdi);
        return;
    }
    case 34: { /* fs_key(&v)：取写盘授权字，只有 fsd/wm/init 能领 */
        int me = sched_current();
        if (!cap_fs_allowed(me)) {
            r->rax = (uint64_t)-1;
            return;
        }
        uint32_t v = cap_fs_key();
        uint64_t pml4 = sched_cr3(me);
        if (!pml4 || vmm_copy_to_user(pml4, r->rdi, &v, (uint32_t)sizeof(v)) < 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        r->rax = 0;
        return;
    }
    case 35: { /* klog(buf, max)：读内核环形日志尾部，给界面看 dmesg */
        uint32_t max = (uint32_t)r->rsi;
        if (max == 0 || max > 8192) {
            max = 8192;
        }
        uint64_t pml4 = sched_cr3(sched_current());
        if (!pml4) {
            r->rax = (uint64_t)-11;
            return;
        }
        char *tmp = (char *)kmalloc(max);
        if (!tmp) {
            r->rax = (uint64_t)-12;
            return;
        }
        uint32_t got = klog_read(tmp, max);
        int err = vmm_copy_to_user(pml4, r->rdi, tmp, got);
        kfree(tmp);
        r->rax = err < 0 ? (uint64_t)-14 : got;
        return;
    }
    case 36: { /* mmap(len, prot)：匿名映射，prot bit0 读 bit1 写 bit2 执行；立即补页 */
        uint64_t len = (r->rdi + 0xFFF) & ~0xFFFull;
        uint64_t prot = r->rsi;
        if (len == 0 || len > (USER_MMAP_END - USER_MMAP_BASE)) {
            r->rax = (uint64_t)-12;
            return;
        }
        int me = sched_current();
        uint64_t pml4 = sched_cr3(me);
        if (!pml4) {
            r->rax = (uint64_t)-11;
            return;
        }
        uint64_t pages = len >> 12;
        uint64_t at_va = 0;
        for (uint64_t va = USER_MMAP_BASE; va + len <= USER_MMAP_END; va += 4096ull) {
            int ok = 1;
            for (uint64_t i = 0; i < pages; i++) {
                if (vmm_user_phys_at(pml4, va + (i << 12)) != 0) {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                at_va = va;
                break;
            }
        }
        if (!at_va) {
            r->rax = (uint64_t)-12;
            return;
        }
        uint64_t flags = VMM_UP_NX;
        if (prot & 2) {
            flags |= VMM_UP_RW;
        }
        if (prot & 4) {
            flags &= ~(uint64_t)VMM_UP_NX;
            flags |= VMM_UP_X;
        }
        for (uint64_t i = 0; i < pages; i++) {
            uint64_t phys = pmm_alloc_page();
            if (!phys) {
                r->rax = (uint64_t)-12;
                return;
            }
            uint8_t *z = (uint8_t *)(phys + hhdm_offset());
            for (int j = 0; j < 4096; j++) {
                z[j] = 0;
            }
            vmm_map_user_flags(pml4, at_va + (i << 12), phys, flags);
        }
        r->rax = at_va;
        return;
    }
    case 37: { /* munmap(addr, len)：归还页。b150 起不再限定匿名映射区，
                 高地址段（map_at 落位的地方）也要能还，否则 PE 镜像卸不掉 */
        uint64_t va = r->rdi & ~0xFFFull;
        uint64_t len = (r->rsi + 0xFFF) & ~0xFFFull;
        if (len == 0 || va + len < va || va < 0x1000ull || va + len > USER_VA_LIMIT) {
            r->rax = (uint64_t)-22;
            return;
        }
        uint64_t pml4 = sched_cr3(sched_current());
        uint64_t freed = 0;
        for (uint64_t i = 0; i < (len >> 12); i++) {
            uint64_t phys = vmm_unmap_in(pml4, va + (i << 12));
            if (phys) {
                pmm_free_page(phys);
                freed++;
            }
        }
        r->rax = freed;
        return;
    }
    case 38: { /* getuid()：0 = 系统身份，1000 = 普通用户 */
        r->rax = (uint64_t)(int64_t)sched_uid(sched_current());
        return;
    }
    case 39: { /* setuid(uid)：只有 uid 0 能改，普通人只能降不能升 */
        int me = sched_current();
        int cur = sched_uid(me);
        int want = (int)r->rdi;
        if (want < 0) {
            r->rax = (uint64_t)-22;
            return;
        }
        if (cur != 0 && want != cur) {
            r->rax = (uint64_t)-1; /* EPERM */
            return;
        }
        sched_set_uid(me, want);
        r->rax = 0;
        return;
    }
    case 40: { /* thread(entry, stack, arg)：共享地址空间的线程 */
        uint64_t entry = r->rdi;
        uint64_t stack = r->rsi;
        uint64_t arg = r->rdx;
        if (!entry || !stack) {
            r->rax = (uint64_t)-22;
            return;
        }
        int t = sched_spawn_thread("thread", entry, stack, arg);
        r->rax = t < 0 ? (uint64_t)-11 : (uint64_t)t;
        return;
    }
    case 41: { /* kill(tid, sig)：终止型信号，9/15 生效，其余记下但不递送 */
        int tid = (int)r->rdi;
        int sig = (int)r->rsi;
        int me = sched_current();
        if (tid < 0 || tid >= SCHED_TASKS) {
            r->rax = (uint64_t)-3;
            return;
        }
        if (sched_uid(me) != 0 && sched_uid(me) != sched_uid(tid)) {
            r->rax = (uint64_t)-1;
            return;
        }
        if (sig != 9 && sig != 15) {
            r->rax = 0; /* 收下，不终止 */
            return;
        }
        r->rax = sched_force_exit(tid, 128 + sig) < 0 ? (uint64_t)-3 : 0;
        return;
    }
    case 42: { /* clock()：TSC，纳秒级，上层自己算差值 */
        uint32_t lo, hi;
        __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        r->rax = ((uint64_t)hi << 32) | lo;
        return;
    }
    case 43: { /* readdir(buf, max)：把内存盘的文件名表抄给用户，返回字节数；给 shell 的 ls */
        int max = (int)r->rsi;
        if (max <= 0 || max > 16384) {
            max = 16384;
        }
        uint64_t pml4 = sched_cr3(sched_current());
        if (!pml4) {
            r->rax = (uint64_t)-11;
            return;
        }
        char *tmp = (char *)kmalloc((uint64_t)max);
        if (!tmp) {
            r->rax = (uint64_t)-12;
            return;
        }
        int got = qfs_list_names(tmp, max);
        int err = vmm_copy_to_user(pml4, r->rdi, tmp, got);
        kfree(tmp);
        r->rax = err < 0 ? (uint64_t)-14 : (uint64_t)got;
        return;
    }
    case 46: { /* https(url, buf, cap)：**已退役**
               *
               * QK 0.3 第二刀：TLS 握手、证书链、记录层加解密全部搬进 tlsd.qe，
               * 内核里不再有 tls.c / x509.c / crypto.c 这几份代码。
               * 号留在冻结表里不回收（只许往末尾追加，绝不回头改旧号），
               * 但真调过来一律 ENOSYS：谁还指望内核替他做 TLS，就让他在开发期当场露出来，
               * 而不是悄悄走一条两套实现并存的暗路。
               */
        kprintf("[https] 46 号已退役，TLS 在 tlsd 服务里（tls.req / tls.rep）\n");
        r->rax = (uint64_t)-38;
        return;
    }
    case 60: { /* modes_info(uva,max)：可用显示模式表，每项 3 个 int(宽/高/bpp) */
        uint64_t pml4 = sched_cr3(sched_current());
        int buf[36];
        int max = (int)r->rsi;
        if (max < 1) max = 12;
        if (max > 12) max = 12;
        int n = fb_modes(buf, max);
        int err = vmm_copy_to_user(pml4, r->rdi, buf, (uint32_t)(n * 3 * (int)sizeof(int)));
        r->rax = err < 0 ? (uint64_t)-14 : (uint64_t)n;
        return;
    }
    case 61: { /* pci_nic(uva)：把找到的网卡信息拷给用户（vendor/device/bar[]） */
        struct pci_dev d;
        for (unsigned i = 0; i < sizeof(d); i++) {
            ((unsigned char *)&d)[i] = 0;
        }
        if (!pci_find_nic(&d)) {
            r->rax = (uint64_t)-1;
            return;
        }
        /* 总线主控必须开：b51 第一次接管时忘了这一步，网卡能读到描述符头
         * （TDH 会前进），但 DMA 读不到缓冲、也写不回状态位，帧根本发不出去。 */
        {
            uint32_t cmd = pci_cfg_read(d.bus, d.slot, d.func, 0x04);
            pci_cfg_write(d.bus, d.slot, d.func, 0x04, cmd | 0x6u);
        }
        if (user_mem_out(r->rdi, &d, (uint32_t)sizeof(d)) != 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        r->rax = 1;
        return;
    }
    case 62: { /* dma_alloc(pages, u64 *out_phys)：分连续物理页并映射进调用者，返回虚拟地址 */
        /* b60：32 个槽位改成记账制。以前是 dslot = (dslot+1)%32 硬轮转，
           用满一圈就把还活着的映射盖掉——netd 只调一次看不出来，多设备就该出事。 */
        uint64_t pml4 = sched_cr3(sched_current());
        uint64_t n = r->rdi;
        if (!pml4 || n == 0 || n > 256) {
            r->rax = (uint64_t)-1;
            return;
        }
        uint64_t phys = pmm_alloc_contig(n);
        if (!phys) {
            r->rax = (uint64_t)-1;
            return;
        }
        /* 清零：DMA 环要么全 0，要么描述符状态位乱飞 */
        uint8_t *z = (uint8_t *)(phys + hhdm_offset());
        for (uint64_t i = 0; i < n * 4096ull; i++) {
            z[i] = 0;
        }
        int slot = -1;
        for (int i = 0; i < 32; i++) {
            if (!g_dma[i].used) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            pmm_free_contig(phys, n);
            kprintf("[dma] 32 个槽位全占着了，先 dma_free\n");
            r->rax = (uint64_t)-1;
            return;
        }
        uint64_t base = 0x24000000ull + (uint64_t)slot * 0x200000ull;
        for (uint64_t i = 0; i < n; i++) {
            vmm_map_user_flags(pml4, base + i * 4096ull, phys + i * 4096ull,
                               VMM_UP_RW | VMM_UP_NX);
        }
        if (r->rsi) {
            user_mem_out(r->rsi, &phys, 8);
        }
        g_dma[slot].used = 1;
        g_dma[slot].pages = (int)n;
        g_dma[slot].phys = phys;
        g_dma[slot].va = base;
        r->rax = base;
        return;
    }
    case 77: { /* dma_free(va, pages)：把 dma_alloc 那段连映射一起还回去 */
        uint64_t pml4 = sched_cr3(sched_current());
        uint64_t va = r->rdi;
        uint64_t n = r->rsi;
        if (!pml4 || va < 0x24000000ull) {
            r->rax = (uint64_t)-1;
            return;
        }
        int slot = (int)((va - 0x24000000ull) / 0x200000ull);
        if (slot < 0 || slot >= 32 || !g_dma[slot].used || g_dma[slot].va != va) {
            r->rax = (uint64_t)-1;
            return;
        }
        if (n == 0) {
            n = (uint64_t)g_dma[slot].pages;
        }
        if (n > (uint64_t)g_dma[slot].pages) {
            n = (uint64_t)g_dma[slot].pages;
        }
        for (uint64_t i = 0; i < n; i++) {
            vmm_unmap_in(pml4, va + i * 4096ull);
        }
        pmm_free_contig(g_dma[slot].phys, n);
        g_dma[slot].used = 0;
        r->rax = 0;
        return;
    }
    case 64: { /* net_ring()：把网络环映射进调用者，返回用户地址（b54） */
        uint64_t pml4 = sched_cr3(sched_current());
        uint64_t va = netring_map_user(pml4);
        r->rax = va ? va : (uint64_t)-1;
        return;
    }
    case 66: { /* net_ring_wait(ms)：睡在环的通道上，等网卡中断或 netd 推帧（b57） */
        sched_block_timed_from(r, netring_chan(), r->rdi);
        r->rax = 0;
        return;
    }
    case 65: { /* net_wake()：netd 投完一帧叫内核起来收（b55） */
        int n = sched_wake(netring_chan());
        netring_note_wake(n);
        r->rax = (uint64_t)n;
        return;
    }
    case 63: { /* uptime_ms()：开机以来的毫秒数（b53，给 ring3 自己算超时） */
        r->rax = timer_ticks();
        return;
    }
    case 58: { /* mouse_info()：bit0 = 滚轮可用（IntelliMouse 四字节包） */
        r->rax = (uint64_t)(mouse_wheel() ? 1 : 0);
        return;
    }
    case 45: { /* ahci(buf)：把 AHCI 窗口与 DMA 物理地址交给 ring3 文件服务 */
        uint64_t pml4 = sched_cr3(sched_current());
        if (!pml4) {
            r->rax = (uint64_t)-11;
            return;
        }
        const struct ahci_share *a = fs_ahci_share();
        int err = vmm_copy_to_user(pml4, r->rdi, a, (uint32_t)sizeof(*a));
        r->rax = err < 0 ? (uint64_t)-14 : (uint64_t)sizeof(*a);
        return;
    }
    case 59: { /* edid_info(uva)：显示器身份（数字 + 名字 + 厂商） */
        uint64_t pml4 = sched_cr3(sched_current());
        const struct edid_info *e = edid_get();
        struct { int d[10]; char name[16]; char vendor[4]; } o;
        o.d[0] = e->valid;
        o.d[1] = e->phys_w_mm;
        o.d[2] = e->phys_h_mm;
        o.d[3] = e->native_w;
        o.d[4] = e->native_h;
        o.d[5] = e->refresh;
        o.d[6] = e->year;
        o.d[7] = e->week;
        o.d[8] = e->product;
        o.d[9] = edid_ppi();
        for (int i = 0; i < 16; i++) o.name[i] = 0;
        for (int i = 0; i < 13 && e->name[i]; i++) o.name[i] = e->name[i];
        for (int i = 0; i < 4; i++) o.vendor[i] = e->vendor[i];
        int err = vmm_copy_to_user(pml4, r->rdi, &o, (uint32_t)sizeof(o));
        r->rax = err < 0 ? (uint64_t)-14 : 0;
        return;
    }
    case 53: { /* disp_info(uva)：屏幕尺寸 / 是否硬件加速 / 显存大小 */
        uint64_t pml4 = sched_cr3(sched_current());
        struct { int w, h, pitch_px, hw, vram_mb, ext; } di;
        uint32_t *px = 0;
        uint64_t w = 0, h = 0, pitch = 0;
        fb_get_screen(&px, &w, &h, &pitch);
        di.w = (int)w;
        di.h = (int)h;
        di.pitch_px = (int)pitch;
        di.hw = disp_hw();
        di.vram_mb = (int)(disp_reg(15) / (1024 * 1024));
        di.ext = fb_is_ext();
        int err = vmm_copy_to_user(pml4, r->rdi, &di, (uint32_t)sizeof(di));
        r->rax = err < 0 ? (uint64_t)-14 : 0;
        return;
    }
    case 54: { /* disp_fill(uva)：硬件矩形填充 */
        uint64_t pml4 = sched_cr3(sched_current());
        struct { int x, y, w, h; uint32_t color; } q;
        if (vmm_copy_from_user(pml4, &q, r->rdi, (uint32_t)sizeof(q)) < 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        disp_fill(q.x, q.y, q.w, q.h, q.color);
        r->rax = 0;
        return;
    }
    case 55: { /* disp_copy(uva)：硬件矩形拷贝 */
        uint64_t pml4 = sched_cr3(sched_current());
        struct { int sx, sy, dx, dy, w, h; } q;
        if (vmm_copy_from_user(pml4, &q, r->rdi, (uint32_t)sizeof(q)) < 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        disp_copy(q.sx, q.sy, q.dx, q.dy, q.w, q.h);
        r->rax = 0;
        return;
    }
    case 56: { /* disp_flush(uva)：让宿主把这块区域刷上新 */
        uint64_t pml4 = sched_cr3(sched_current());
        struct { int x, y, w, h; } q;
        if (vmm_copy_from_user(pml4, &q, r->rdi, (uint32_t)sizeof(q)) < 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        disp_flush(q.x, q.y, q.w, q.h);
        r->rax = 0;
        return;
    }
    case 73: { /* fork()：复制地址空间（CoW），子进程从同一个点返回 0 */
        int child = proc_fork(r);
        r->rax = child < 0 ? (uint64_t)(int64_t)child : (uint64_t)(unsigned)child;
        return;
    }
    case 74: { /* net_call(struct qk_netcall*)：ring3 借 netd 的套接字
               *
               * 第二刀的第一层：TCP 早就搬进 netd 了，但只有内核能用（net_call_ms）。
               * 这里补一条纯转发，让用户态进程也能 connect/send/recv ——
               * 内核不碰 TCP 逻辑，只搬数据、压住并发（net_call_ms 里那把锁）。 */
        struct qk_netcall nc;
        uint64_t pml4 = sched_cr3(sched_current());
        if (!pml4 || vmm_copy_from_user(pml4, &nc, r->rdi, (uint32_t)sizeof(nc)) < 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        if (nc.len > QK_NETCALL_IN_MAX || nc.omax > QK_NETCALL_OUT_MAX) {
            r->rax = (uint64_t)-22;
            return;
        }
        uint8_t *inb = 0;
        uint8_t *outb = 0;
        if (nc.len) {
            inb = (uint8_t *)kmalloc((size_t)nc.len);
            if (!inb) {
                r->rax = (uint64_t)-12;
                return;
            }
            if (vmm_copy_from_user(pml4, inb, nc.in_uva, (uint32_t)nc.len) < 0) {
                kfree(inb);
                r->rax = (uint64_t)-14;
                return;
            }
        }
        if (nc.omax) {
            outb = (uint8_t *)kmalloc((size_t)nc.omax);
            if (!outb) {
                if (inb) {
                    kfree(inb);
                }
                r->rax = (uint64_t)-12;
                return;
            }
        }
        /* b145：套接字只有一条路——ring3 的 netd。网卡退到内核自带驱动时
           已经没有第二个 TCP 实现能接，宁可让调用方拿到失败，也不要并行两套。 */
        int rc = net_call_ms((unsigned)nc.op, inb, (unsigned)nc.len, outb, (int)nc.omax,
                             (int)(nc.ms > 60000 ? 60000 : nc.ms));
        if (rc >= 0 && outb && nc.omax) {
            int n = rc < (int)nc.omax ? rc : (int)nc.omax;
            if (vmm_copy_to_user(pml4, nc.out_uva, outb, (uint32_t)n) < 0) {
                rc = -14;
            } else {
                rc = n;
            }
        }
        if (inb) {
            kfree(inb);
        }
        if (outb) {
            kfree(outb);
        }
        r->rax = (uint64_t)(int64_t)rc;
        return;
    }
    case 75: { /* fd_stats(uva,max)：句柄池与引用计数的现场，给自证程序看 */
        char b[256];
        int objs = 0, refs = 0;
        int cap = kfile_obj_stats(&objs, &refs);
        char *p = b;
        p[0] = 'o';
        p[1] = 'b';
        p[2] = 'j';
        p[3] = 's';
        p[4] = ' ';
        int n = 5;
        char t[16];
        int k = 0;
        int v = objs;
        if (v == 0) {
            t[k++] = '0';
        }
        while (v) {
            t[k++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (k > 0) {
            b[n++] = t[--k];
        }
        b[n++] = '/';
        k = 0;
        v = cap;
        if (v == 0) {
            t[k++] = '0';
        }
        while (v) {
            t[k++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (k > 0) {
            b[n++] = t[--k];
        }
        b[n++] = ' ';
        b[n++] = 'r';
        b[n++] = 'e';
        b[n++] = 'f';
        b[n++] = 's';
        b[n++] = ' ';
        k = 0;
        v = refs;
        if (v == 0) {
            t[k++] = '0';
        }
        while (v) {
            t[k++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (k > 0) {
            b[n++] = t[--k];
        }
        b[n++] = '\n';
        /* 每任务一行：句柄是进程私有的，谁的表现在挂几个一目了然 */
        n += kfile_task_fd_report(b + n, (int)sizeof(b) - n);
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 76: { /* slab_stats(uva,max)：几块板、几个槽、几个在用 */
        uint64_t pages = 0, objs = 0, inuse = 0;
        slab_stats(&pages, &objs, &inuse);
        char b[96];
        char *p = b;
        const char *tags[3] = {"pages ", "objs ", "inuse "};
        uint64_t vals[3] = {pages, objs, inuse};
        int n = 0;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; tags[i][j]; j++) {
                p[n++] = tags[i][j];
            }
            char t[24];
            int k = 0;
            uint64_t v = vals[i];
            if (v == 0) {
                t[k++] = '0';
            }
            while (v) {
                t[k++] = (char)('0' + (int)(v % 10));
                v /= 10;
            }
            while (k > 0) {
                p[n++] = t[--k];
            }
            p[n++] = i == 2 ? '\n' : ' ';
        }
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 81: { /* ldev_claim(id)：认领老硬件，返回事件管道的 fd，别人拿着 -16 */
        int id = (int)r->rdi;
        r->rax = (uint64_t)(int64_t)ldev_claim((int)sched_current(), id);
        return;
    }
    case 82: { /* kbd_feed(buf, len)：属主把扫描码交给键盘翻译器（kbdsvc 的 fd 3） */
        int me = (int)sched_current();
        if (ldev_owner(1) != me) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int len = (int)r->rsi;
        if (len <= 0 || len > 128) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        unsigned char tmp[128];
        if (vmm_copy_from_user(read_cr3(), tmp, r->rdi, (uint32_t)len) < 0) {
            r->rax = (uint64_t)(int64_t)-2;
            return;
        }
        struct pipe *p = keyboard_pipe();
        if (p) {
            pipe_write(p, tmp, len);
            sched_wake((uint64_t)p);
        }
        r->rax = (uint64_t)(int64_t)len;
        return;
    }
    case 84: { /* mouse_feed(buf, len)：属主把 AUX 字节交给鼠标翻译器（moused 的 fd 3） */
        int me = (int)sched_current();
        if (ldev_owner(2) != me) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int len = (int)r->rsi;
        if (len <= 0 || len > 128) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        unsigned char tmp[128];
        if (vmm_copy_from_user(read_cr3(), tmp, r->rdi, (uint32_t)len) < 0) {
            r->rax = (uint64_t)(int64_t)-2;
            return;
        }
        struct pipe *p = mouse_pipe();
        if (p) {
            pipe_write(p, tmp, len);
            sched_wake((uint64_t)p);
        }
        r->rax = (uint64_t)(int64_t)len;
        return;
    }
    case 83: { /* ldev_stats(buf, max)：念一遍老硬件的属主与事件数 */
        int max = (int)r->rsi;
        if (max <= 0 || max > 1024) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        char *b = (char *)kmalloc((size_t)max);
        if (!b) {
            r->rax = (uint64_t)(int64_t)-12;
            return;
        }
        int n = ldev_stats(b, max);
        int ok = (vmm_copy_to_user(read_cr3(), r->rdi, b, (uint32_t)n) >= 0) ? n : -2;
        kfree(b);
        r->rax = (uint64_t)(int64_t)ok;
        return;
    }
    case 78: { /* uva_stats(uva,max)：统一校验的账本（检查次数 / 拒绝 / 回绕） */
        char b[160];
        int n = uva_stats_str(b, (int)sizeof(b));
        if (n <= 0) {
            r->rax = (uint64_t)-1;
            return;
        }
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            r->rax = (uint64_t)-14;
            return;
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 80: { /* exec(path, args)：原地换程序（第三刀最后一条） */
        int rc = proc_exec(r);
        if (rc < 0) {
            r->rax = (uint64_t)(int64_t)rc; /* 失败：老程序接着跑 */
        }
        return;
    }
    case 79: { /* mm_info(uva,max)：这个任务地址空间的区间表（mm 结构的对外面） */
        char *b = (char *)kmalloc(1024);
        if (!b) {
            r->rax = (uint64_t)-1;
            return;
        }
        int n = mm_info(b, 1024);
        if (n <= 0) {
            kfree(b);
            r->rax = (uint64_t)-1;
            return;
        }
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            kfree(b);
            r->rax = (uint64_t)-14;
            return;
        }
        kfree(b);
        r->rax = (uint64_t)n;
        return;
    }
    case 85: { /* kbd_inject(sc)：USB 键盘属主把扫描码注入键盘管道 */
        if (ldev_owner(3) != sched_current()) {
            r->rax = (uint64_t)-16;
            return;
        }
        kbd_inject_scancode((unsigned char)(r->rdi & 0xFF));
        r->rax = 0;
        return;
    }
    case 86: { /* mouse_inject(dx, dy, btn)：USB 鼠标属主把运动注入鼠标管道 */
        if (ldev_owner(4) != sched_current()) {
            r->rax = (uint64_t)-16;
            return;
        }
        struct pipe *p = mouse_pipe();
        if (!p) {
            r->rax = (uint64_t)-1;
            return;
        }
        int dx = (int)(int8_t)(r->rdi & 0xFF);
        int dy = (int)(int8_t)(r->rsi & 0xFF);
        unsigned btn = (unsigned)(r->rdx & 0x07);
        /* PS/2 三字节包：bit3 恒 1，y 轴方向与 HID 相反 */
        uint8_t b[3];
        b[0] = (uint8_t)(0x08 | btn);
        b[1] = (uint8_t)(dx & 0xFF);
        b[2] = (uint8_t)((-dy) & 0xFF);
        pipe_write(p, b, 3);
        r->rax = 0;
        return;
    }
    case 87: { /* surface_grab(tid, uva, cap)：桌面把一块画布的像素抄出来
                 QK 0.3 屏幕归 ring3 的 dsk.qe，内核不再合成；dsk 要显示 .qe 的画布
                 只能走这里。权限只给屏幕属主（dsk）和 admin，别人拿 -13。
                 tid < 0 表示第一块活着的画布。
                 返回 (h<<32)|(w<<16)|行数，0 表示没有画布，负数表示错。 */
        int me = (int)sched_current();
        if (screen_owner() != me && !cap_admin_allowed(me)) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int want = (int)(int64_t)r->rdi;
        int cap = (int)r->rdx;
        if (cap <= 0 || cap > (4 << 20)) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        int info[4];
        int n = surface_grab(me, want, r->rsi, cap, info);
        if (n < 0) {
            r->rax = (uint64_t)(int64_t)n;
            return;
        }
        uint64_t packed = ((uint64_t)(info[2] & 0xFFFF) << 32) | ((uint64_t)(info[1] & 0xFFFF) << 16) |
                          (uint64_t)(n & 0xFFFF);
        r->rax = packed;
        return;
    }
    case 88: { /* surface_list(uva, max)：一行一个 "tid w h"，给桌面列画布 */
        int me = (int)sched_current();
        if (screen_owner() != me && !cap_admin_allowed(me)) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int max = (int)r->rsi;
        if (max <= 0 || max > 512) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        char tmp[512];
        int n = surface_list(me, tmp, max);
        if (n < 0) {
            r->rax = (uint64_t)(int64_t)n;
            return;
        }
        if (n > 0 && user_mem_out(r->rdi, tmp, (uint32_t)n) != 0) {
            r->rax = (uint64_t)(int64_t)-12;
            return;
        }
        r->rax = (uint64_t)n;
        return;
    }
    case 91: { /* evt_post(tid, kind, xy)：桌面把点击投给某块画布的主人。
                 只有屏幕属主（dsk）能投，免得谁都往别人队列里塞。 */
        int me = (int)sched_current();
        if (screen_owner() != me && !cap_admin_allowed(me)) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int tid = (int)r->rdi;
        int kind = (int)r->rsi;
        int xy = (int)r->rdx;
        int x = (xy >> 16) & 0xFFFF;
        int y = xy & 0xFFFF;
        if (kind <= 0 || kind > 8) {
            r->rax = (uint64_t)(int64_t)-9;
            return;
        }
        r->rax = (uint64_t)(int64_t)evt_post(tid, kind, x, y);
        return;
    }
    case 93: { /* surface_share(tid, uva)：把画布的物理页共享映射进我这儿
                  （不再是拷一份），dsk 就能直接往画布上写事件 */
        int me = (int)sched_current();
        if (screen_owner() != me && !cap_admin_allowed(me)) {
            r->rax = (uint64_t)(int64_t)-13;
            return;
        }
        int n = surface_share((int)(int64_t)r->rdi, r->rsi);
        r->rax = (uint64_t)(int64_t)n;
        return;
    }
    case 92: { /* evt_get(uva)：画布程序读自己收到的点击/松开/拖动。
                 照抄 35 号（时间）那条已经验证能写进用户内存的路子：
                 user_mem_out 直接拷，不自己逐字节拼物理地址。 */
        int me = (int)sched_current();
        int out[3];
        if (evt_get(me, out) != 1) {
            out[0] = 0;
            out[1] = 0;
            out[2] = 0;
        }
        user_mem_out(r->rdi, out, sizeof(out));
        /* 双保险：三条信息也塞进返回值（kind<<40 | x<<20 | y）。
           用户内存回写在这台机器上第一次之后就不灵，但返回值这条通道是通的，
           用户态 qklib 优先按返回值填 out。 */
        r->rax = ((uint64_t)(unsigned)out[0] << 40) |
                 ((uint64_t)(unsigned)(out[1] & 0xFFFFF) << 20) |
                 (uint64_t)(unsigned)(out[2] & 0xFFFFF);
        return;
    }
    case 89: { /* map_at(uva, len, prot)：按指定地址映射。
                 b150：PE 的首选基址是 0x140000000 这种，低区 mmap 分配器
                 只有 64 MiB，装不下也不该让加载器去猜。只放行两条带：
                 匿名映射区与高地址段；代码/栈/堆/网络环一律不许落。 */
        uint64_t va = r->rdi & ~0xFFFull;
        uint64_t len = (r->rsi + 0xFFF) & ~0xFFFull;
        uint64_t prot = r->rdx;
        if (len == 0 || va + len < va || va + len > USER_VA_LIMIT) {
            r->rax = (uint64_t)(int64_t)-22;
            return;
        }
        int in_lo = (va >= USER_MMAP_BASE && va + len <= USER_MMAP_END);
        int in_hi = (va >= USER_HI_BAND_BASE && va + len <= USER_VA_LIMIT);
        if (!in_lo && !in_hi) {
            r->rax = (uint64_t)(int64_t)-22;
            return;
        }
        uint64_t pml4 = sched_cr3(sched_current());
        if (!pml4) {
            r->rax = (uint64_t)(int64_t)-11;
            return;
        }
        uint64_t pages = len >> 12;
        for (uint64_t i = 0; i < pages; i++) {
            if (vmm_user_phys_at(pml4, va + (i << 12)) != 0) {
                r->rax = (uint64_t)(int64_t)-17; /* 这块已经有人了 */
                return;
            }
        }
        uint64_t flags = VMM_UP_NX;
        if (prot & 2) {
            flags |= VMM_UP_RW;
        }
        if (prot & 4) {
            flags &= ~(uint64_t)VMM_UP_NX;
            flags |= VMM_UP_X;
        }
        for (uint64_t i = 0; i < pages; i++) {
            uint64_t phys = pmm_alloc_page();
            if (!phys) {
                r->rax = (uint64_t)(int64_t)-12;
                return;
            }
            uint8_t *z = (uint8_t *)(phys + hhdm_offset());
            for (int j = 0; j < 4096; j++) {
                z[j] = 0;
            }
            vmm_map_user_flags(pml4, va + (i << 12), phys, flags);
        }
        r->rax = va;
        return;
    }
    case 90: { /* abi_find(name, len)：按名字反查 syscall 号。
                 b152：MONO 的 QK32 层不再硬编号，符号解析走这张冻结表——
                 号一旦挪了，这边立刻回 -2，而不是悄悄调到别的号上去。 */
        char nm[40];
        uint32_t len = (uint32_t)r->rsi;
        if (len == 0 || len >= sizeof(nm)) {
            r->rax = (uint64_t)(int64_t)-22;
            return;
        }
        if (user_mem(r->rdi, nm, len) != 0) {
            r->rax = (uint64_t)(int64_t)-14; /* EFAULT */
            return;
        }
        nm[len] = 0;
        r->rax = (uint64_t)(int64_t)abi_find(nm, (int)len);
        return;
    }
    case 67: { /* dev_enum(uva,max)：一行一个 PCI 设备，给 ring3 驱动的枚举用 */
        char *b = (char *)kmalloc(1400);
        if (!b) {
            r->rax = (uint64_t)-1;
            return;
        }
        int n = devow_enum(b, 1400);
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            n = -1;
        }
        kfree(b);
        r->rax = (uint64_t)(int64_t)n;
        return;
    }
    case 68: { /* dev_claim(idx)：认领一个设备，成功 0；别人拿着 -2 */
        r->rax = (uint64_t)(int64_t)devow_claim(sched_current(), (int)r->rdi);
        return;
    }
    case 69: { /* dev_irq_open(idx)：开中断事件口，返回只读 fd */
        r->rax = (uint64_t)(int64_t)devow_irq_open(sched_current(), (int)r->rdi);
        return;
    }
    case 70: { /* dev_irq_ack(idx)：处理完了，放开这条中断线 */
        r->rax = (uint64_t)(int64_t)devow_irq_ack(sched_current(), (int)r->rdi);
        return;
    }
    case 71: { /* dev_release(idx)：交还设备（卸载驱动 / 热拔） */
        r->rax = (uint64_t)(int64_t)devow_release(sched_current(), (int)r->rdi);
        return;
    }
    case 72: { /* abi_info(uva,max)：把冻结的 syscall 表抄给用户 */
        char *b = (char *)kmalloc(1024);
        if (!b) {
            r->rax = (uint64_t)-1;
            return;
        }
        int n = abi_dump(b, 1024);
        if (user_mem_out(r->rdi, b, (uint32_t)n) != 0) {
            n = -1;
        }
        kfree(b);
        r->rax = (uint64_t)(int64_t)n;
        return;
    }
    case 57: { /* mmio_map(phys,len)：把设备寄存器窗映射进调用者地址空间 */
        uint64_t pml4 = sched_cr3(sched_current());
        uint64_t phys = r->rdi;
        uint64_t len = r->rsi;
        if (!pml4 || len == 0 || len > 0x40000) {
            r->rax = (uint64_t)-1;
            return;
        }
        static int slot;
        uint64_t base = 0x20000000ull + (uint64_t)slot * 0x200000ull;
        slot = (slot + 1) % 32;
        uint64_t start = phys & ~0xFFFull;
        int pages = (int)((phys - start + len + 4095) / 4096);
        /* QK 0.3：寄存器窗只交给设备的属主。别人拿着就是 -13，
           没人认领的窗口先放行打一行提醒（老驱动还没迁完，收紧放 b124）。 */
        {
            int tk = sched_current();
            int gate = devow_map_gate(tk, start, (uint64_t)pages * 4096);
            if (gate < 0 && gate != -2) {
                kprintf("[devow] task %d 想映射别人手里的窗口 %p，拒绝\n", tk, (void *)start);
                r->rax = (uint64_t)-13;
                return;
            }
            if (gate == -2) {
                /* b124：没人认领的窗口也不放了。驱动必须走"认领 -> 映射"这条路，
                   谁也不能顺手把整个设备的寄存器窗摸走。 */
                kprintf("[devow] task %d 想映射没人认领的窗口 %p，拒绝（先 claim）\n",
                        tk, (void *)start);
                r->rax = (uint64_t)-13;
                return;
            }
        }
        for (int i = 0; i < pages; i++) {
            vmm_map_user_flags(pml4, base + (uint64_t)i * 4096, start + (uint64_t)i * 4096,
                               VMM_UP_RW | VMM_UP_NX | VMM_UP_PCD);
        }
        r->rax = base + (phys - start);
        return;
    }
    case 33: { /* brk(addr)：堆顶，按需分页，返回可用上限 */
        uint64_t want = r->rdi;
        if (want == 0 || want > USER_HEAP_END) {
            want = USER_HEAP_END;
        }
        r->rax = want;
        return;
    }
    default:
        kprintf("[syscall] unknown nr %lu from cs=%p rip=%p\n",
                r->rax, (void *)r->cs, (void *)r->rip);
        r->rax = (uint64_t)-1;
        return;
    }
}

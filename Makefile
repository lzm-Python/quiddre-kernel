CC      := clang
NASM    := nasm
LD      := ld.lld
LIMINE  := boot/limine/limine
XORRISO := xorriso

CFLAGS := --target=x86_64-elf -std=gnu11 -ffreestanding \
          -fstack-protector-strong -mstack-protector-guard=global \
          -fno-stack-check -fno-ident -fno-asynchronous-unwind-tables -fno-lto -fno-PIC -fno-pie \
          -mno-red-zone -fno-omit-frame-pointer \
          -mcmodel=kernel -mno-sse -mno-sse2 -mno-mmx -mno-80387 -mno-avx \
          -Wall -Wextra -Wno-unused-parameter -O2 -g -I. -Ikernel -Iinclude -DQK_DESKTOP_FIRST=$(if $(DESKTOP),$(DESKTOP),0)

LDFLAGS := -T linker.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64

# b145：TCP 状态机只活在 ring3（netd.qe），内核不再链接 qktcp.c，tcp.c 内核壳已删
SRCS_C := $(filter-out kernel/qktcp.c,$(wildcard kernel/*.c))
OBJS   := $(SRCS_C:.c=.o) kernel/isr.o

# 第四批：用户态程序与 qfs 盘镜像
USRDIR    := build/usr
USER_SRCS := $(wildcard boot/usr/*.S)
USER_OBJS := $(patsubst boot/usr/%.S,$(USRDIR)/%.o,$(USER_SRCS))
USER_QES  := $(patsubst boot/usr/%.S,$(USRDIR)/%.qe,$(USER_SRCS))
QFS       := build/qfs.img

# 第五批：用 C 写的用户程序（自带 crt0 + 最小 libc）
UCFLAGS := --target=x86_64-elf -std=gnu11 -ffreestanding \
           -fstack-protector-strong -mstack-protector-guard=global -fno-pic \
           -fno-pie -mno-red-zone -mcmodel=small -mno-sse -mno-sse2 -mno-mmx -mno-80387 \
           -Wall -Wextra -O2 -nostdlib -Iboot/usr/c -Iinclude
UCDIR    := build/uc
UC_OBJS  := $(UCDIR)/crt0.o $(UCDIR)/libc.o
UC_PROGS := fsw ipc ipc-child kbtest block kbdsvc kbcli moused mousecli fsd paint hi wm fut thr kshell dsk demo qbrowser netd drvprobe cowtest tlsd fdtest mtest exchild extest drvhost drvusb mono
# b115：程序必须跟着头文件一起重编。之前只盯 .c，改了字库/接口的头文件后
# 老二进制一直留在包里，历史调试打印就是这么混进真机镜像的。
UC_HDRS  := $(wildcard boot/usr/c/*.h)
UC_QES   := $(patsubst %,$(UCDIR)/%.qe,$(UC_PROGS))

# 第十七批：所有程序都内嵌进内核，sys_spawn 只按名字查内存表，不再碰盘
EMBED_NAMES := $(UC_PROGS) hello spin fault
EMBED_OBJS  := $(patsubst %,$(UCDIR)/%.blob.o,$(EMBED_NAMES))
ASM_QES     := hello spin fault
BLOBTAB     := $(UCDIR)/blobtab.o

$(UCDIR)/crt0.o: boot/usr/c/crt0.S
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

$(UCDIR)/libc.o: boot/usr/c/libc.c boot/usr/c/libc.h
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

$(UCDIR)/%.o: boot/usr/c/%.c boot/usr/c/libc.h $(UC_HDRS)
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

# b59：netd 跟内核共用一份 TCP 状态机（kernel/qktcp.c），用用户态口径再编一份
$(UCDIR)/qktcp.o: kernel/qktcp.c include/qktcp.h
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

# QK 0.3 第二刀：TLS 源码（kernel/crypto.c、pk.c、x509.c、tls.c）按用户口径再编一份
$(UCDIR)/ktls.o: boot/usr/c/ktls.c boot/usr/c/port/k.h $(wildcard kernel/tls/*.c) $(UC_HDRS)
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -Ikernel -c -o $@ $<

$(UCDIR)/ktlshim.o: boot/usr/c/ktlshim.c $(UC_HDRS) include/qknet.h
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

$(UCDIR)/tlsd.qe: $(UCDIR)/tlsd.o $(UCDIR)/ktls.o $(UCDIR)/ktlshim.o $(UC_OBJS) boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
		-o $@ $(UC_OBJS) $(UCDIR)/tlsd.o $(UCDIR)/ktls.o $(UCDIR)/ktlshim.o

# mono.qe：PE 解析器 + 内嵌最小 PE 样本，单独编一个样本对象进去
$(UCDIR)/mono_sample.o: boot/usr/c/mono_sample.c
	@mkdir -p $(UCDIR)
	$(CC) $(UCFLAGS) -c -o $@ $<

$(UCDIR)/mono.qe: $(UCDIR)/mono.o $(UCDIR)/mono_sample.o $(UC_OBJS) boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
		-o $@ $(UC_OBJS) $(UCDIR)/mono.o $(UCDIR)/mono_sample.o

$(UCDIR)/netd.qe: $(UCDIR)/netd.o $(UCDIR)/qktcp.o $(UC_OBJS) boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
		-o $@ $(UC_OBJS) $(UCDIR)/qktcp.o $(UCDIR)/netd.o

$(UCDIR)/qbrowser.qe: $(UCDIR)/qbrowser.o $(UCDIR)/tlscli.o $(UC_OBJS) boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
		-o $@ $(UC_OBJS) $(UCDIR)/qbrowser.o $(UCDIR)/tlscli.o

$(UCDIR)/%.qe: $(UCDIR)/%.o $(UC_OBJS) boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
		-o $@ $(UC_OBJS) $<

KERNEL := qk.elf
ISO    := qk.iso
# 0 = 命令行版（kshell 优先），1 = 桌面版（wm 优先）：make DESKTOP=1 ISO=qk-desktop.iso iso
DESKTOP ?= 0
ISODIR := build/iso

.PHONY: all clean run run-gui run-disk iso usr qfs

all: $(KERNEL) $(UC_QES)

kernel/font8x16.h: tools/genfont.py
	python3 tools/genfont.py > $@

kernel/fb.o: kernel/font8x16.h

# DESKTOP 变了必须重编 init.c，否则 ISO 名字变了内容还是旧口径（踩过一次）
# 只在口径真的变了才改写时间戳，让 init.o / qk.elf 重编
$(shell mkdir -p build && [ "$$(cat build/.desk-stamp 2>/dev/null)" = "$(DESKTOP)" ] || echo "$(DESKTOP)" > build/.desk-stamp)

build/.desk-stamp:
	@mkdir -p build
	@echo "$(DESKTOP)" > $@

kernel/init.o: build/.desk-stamp

$(KERNEL): build/.desk-stamp

kernel/%.o: kernel/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

kernel/%.o: kernel/%.asm
	$(NASM) -f elf64 $< -o $@

# 汇编写的测试程序先拷一份到 uc/，这样内嵌符号统一是 _binary_uc_*
$(patsubst %,$(UCDIR)/%.qe,$(ASM_QES)): $(UCDIR)/%.qe: $(USRDIR)/%.qe
	cp $< $@

$(UCDIR)/%.blob.o: $(UCDIR)/%.qe
	cd $(UCDIR) && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 $*.qe $*.blob.o

# 程序名单变了就得重生成符号表：只盯 genblobtab.py 会漏掉新增的程序
$(UCDIR)/.proglist: Makefile
	@mkdir -p $(UCDIR)
	@echo "$(UC_PROGS)" > $@

$(UCDIR)/blobtab.c: tools/genblobtab.py $(UCDIR)/.proglist
	@mkdir -p $(UCDIR)
	python3 tools/genblobtab.py $(UC_PROGS) hello spin fault > $@

$(BLOBTAB): $(UCDIR)/blobtab.c
	$(CC) $(CFLAGS) -c -o $@ $<

$(KERNEL): $(OBJS) $(BLOBTAB) $(EMBED_OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS) $(BLOBTAB) $(EMBED_OBJS)
	@echo "built $@ ($$(stat -c%s $@) bytes)"

$(LIMINE):
	cd boot/limine && $(CC) -std=c99 -D_FILE_OFFSET_BITS=64 -O2 limine.c -o limine

$(USRDIR)/%.o: boot/usr/%.S
	@mkdir -p $(USRDIR)
	$(CC) --target=x86_64-elf -c -nostdlib $< -o $@

$(USRDIR)/%.qe: $(USRDIR)/%.o boot/usr/usr.ld
	$(LD) -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 -o $@ $<
	@echo "built $@ ($$(stat -c%s $@) bytes)"

usr: $(USER_QES) $(UC_QES)

# 真链接器产出的 PE：gcc 编 ELF 目标，GNU ld 用 i386pep 直接链接成 PE32+。
# 这台机器装不上 mingw（apt 源被内网代理挡），但 binutils 的 ld 带 PE 目标，
# 所以"真编译器/真链接器产物"这条路还走得通，只是没有导入库（要 dlltool）。
$(UCDIR)/real.exe: tools/petest/real.c
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real.o tools/petest/real.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real.o $(UCDIR)/real2.o
	ld -m i386pep -e entry -o $@ $(UCDIR)/real2.o 2>/dev/null || \
		ld -m i386pep -e entry -o $@ $(UCDIR)/real2.o
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# 导入库：dlltool 装不上，于是反过来——先造一个只有导出表的假 KERNEL32.dll，
# 让 ld --out-implib 自己吐出标准 import library（.idata$2/$4/$5/$6/$7 那套）。
$(UCDIR)/libk32.a: tools/petest/fake_k32.c
	@mkdir -p $(UCDIR)
	gcc -c -fno-pic -o $(UCDIR)/k32.o tools/petest/fake_k32.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/k32.o $(UCDIR)/k32b.o
	ld -m i386pep --dll --export-all-symbols --out-implib $@ \
		-o $(UCDIR)/KERNEL32.dll $(UCDIR)/k32b.o
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# 真 gcc 代码靠 __imp_WriteFile 取 IAT 槽再间接调，等价于 __declspec(dllimport)。
$(UCDIR)/real3.exe: tools/petest/real3.c $(UCDIR)/libk32.a
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real3.o tools/petest/real3.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real3.o $(UCDIR)/real3b.o
	ld -m i386pep -e entry -o $@ $(UCDIR)/real3b.o -L$(UCDIR) -lk32
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# 同一个 import library，这次把一整套常用 KERNEL32 名字都用上。
$(UCDIR)/real4.exe: tools/petest/real4.c $(UCDIR)/libk32.a
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real4.o tools/petest/real4.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real4.o $(UCDIR)/real4b.o
	ld -m i386pep -e entry -o $@ $(UCDIR)/real4b.o -L$(UCDIR) -lk32
	@echo "built $@ ($$(stat -c%s $@) bytes)"

$(UCDIR)/real5.exe: tools/petest/real5.c $(UCDIR)/libk32.a
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real5.o tools/petest/real5.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real5.o $(UCDIR)/real5b.o
	ld -m i386pep -e entry -o $@ $(UCDIR)/real5b.o -L$(UCDIR) -lk32
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# b163：一条真调用链，三层各自 push/sub，加链式续段、xmm 和机器帧。
$(UCDIR)/real9.exe: tools/petest/real9.c $(UCDIR)/libk32.a tools/mkpdata.py
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -fcf-protection=none \
		-o $(UCDIR)/real9.o tools/petest/real9.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real9.o $(UCDIR)/real9b.o
	ld -m i386pep -e entry -o $(UCDIR)/real9raw.exe $(UCDIR)/real9b.o -L$(UCDIR) -lk32
	python3 tools/mkpdata.py $(UCDIR)/real9raw.exe $@
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# 真 PE 的 TLS 目录：链接之后由 mktls.py 挂上去（gcc 产不出 PE 那套模型）。
$(UCDIR)/real8.exe: tools/petest/real8.c $(UCDIR)/libk32.a tools/mkpdata.py
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -fcf-protection=none \
		-o $(UCDIR)/real8.o tools/petest/real8.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real8.o $(UCDIR)/real8b.o
	ld -m i386pep -e entry -o $(UCDIR)/real8raw.exe $(UCDIR)/real8b.o -L$(UCDIR) -lk32
	python3 tools/mkpdata.py $(UCDIR)/real8raw.exe $@
	@echo "built $@ ($$(stat -c%s $@) bytes)"

# 异常表也一样：链接之后由 mkpdata.py 挂 .pdata + UNWIND_INFO。
$(UCDIR)/real7.exe: tools/petest/real7.c $(UCDIR)/libk32.a tools/mkpdata.py
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real7.o tools/petest/real7.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real7.o $(UCDIR)/real7b.o
	ld -m i386pep -e entry -o $(UCDIR)/real7raw.exe $(UCDIR)/real7b.o -L$(UCDIR) -lk32
	python3 tools/mkpdata.py $(UCDIR)/real7raw.exe $@
	@echo "built $@ ($$(stat -c%s $@) bytes)"

$(UCDIR)/real6.exe: tools/petest/real6.c $(UCDIR)/libk32.a tools/mktls.py
	@mkdir -p $(UCDIR)
	gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
		-fno-asynchronous-unwind-tables -o $(UCDIR)/real6.o tools/petest/real6.c
	objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame \
		$(UCDIR)/real6.o $(UCDIR)/real6b.o
	ld -m i386pep -e entry -o $(UCDIR)/real6raw.exe $(UCDIR)/real6b.o -L$(UCDIR) -lk32
	python3 tools/mktls.py $(UCDIR)/real6raw.exe $@
	@echo "built $@ ($$(stat -c%s $@) bytes)"

$(UCDIR)/demo.exe: tools/mkpe.py
	@mkdir -p $(UCDIR)
	python3 tools/mkpe.py --exe $@

$(QFS): usr tools/mkfs_qfs.py $(UCDIR)/demo.exe $(UCDIR)/real.exe $(UCDIR)/real3.exe $(UCDIR)/real5.exe $(UCDIR)/real6.exe $(UCDIR)/real7.exe $(UCDIR)/real8.exe $(UCDIR)/real9.exe $(UCDIR)/real4.exe
	python3 tools/mkfs_qfs.py --out $(QFS) --size-mb 16 --dir $(USRDIR) \
		--add readme.txt:tools/qfs-readme.txt --add demo.exe:$(UCDIR)/demo.exe --add real.exe:$(UCDIR)/real.exe --add real3.exe:$(UCDIR)/real3.exe --add real5.exe:$(UCDIR)/real5.exe --add real6.exe:$(UCDIR)/real6.exe --add real7.exe:$(UCDIR)/real7.exe --add real8.exe:$(UCDIR)/real8.exe --add real9.exe:$(UCDIR)/real9.exe --add real4.exe:$(UCDIR)/real4.exe \
		$(foreach q,$(UC_QES),--add $(notdir $(q)):$(q))

qfs: $(QFS)

iso: all $(LIMINE) $(QFS)
	rm -rf $(ISODIR)
	mkdir -p $(ISODIR)/boot/limine $(ISODIR)/EFI/BOOT
	cp $(KERNEL) $(ISODIR)/boot/qk.elf
	cp $(QFS) $(ISODIR)/boot/qfs.img
	cp boot/limine.conf $(ISODIR)/boot/limine.conf
	@if [ -n "$(SELFTEST)" ]; then \
		printf '    cmdline: qk.selftest=1\n' >> $(ISODIR)/boot/limine.conf; \
		echo "selftest build: cmdline qk.selftest=1 已写进引导配置"; \
	fi
	cp boot/limine/limine-bios.sys boot/limine/limine-bios-cd.bin boot/limine/limine-uefi-cd.bin $(ISODIR)/boot/limine/
	cp boot/limine/BOOTX64.EFI $(ISODIR)/EFI/BOOT/
	$(XORRISO) -as mkisofs -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image \
		--protective-msdos-label $(ISODIR) -o $(ISO)
	$(LIMINE) bios-install $(ISO)
	@echo "built $(ISO) ($$(stat -c%s $(ISO)) bytes)"

run: iso
	qemu-system-x86_64 -M pc -m 256M -cdrom $(ISO) -serial stdio -display none -no-reboot

# 第四批的验证姿势：q35 没有 legacy ide，跑 ata 要用 pc 机型挂一块盘
run-disk: iso
	qemu-system-x86_64 -M pc -m 256M -cdrom $(ISO) \
		-drive file=$(QFS),format=raw,if=ide,index=0 \
		-serial stdio -no-reboot

run-gui: iso
	qemu-system-x86_64 -M q35 -m 256M -cdrom $(ISO) -serial stdio -no-reboot

clean:
	rm -f kernel/*.o kernel/font8x16.h $(KERNEL) $(ISO)
	rm -rf build

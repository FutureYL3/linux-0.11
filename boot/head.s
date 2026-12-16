/*
 *  linux/boot/head.s
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 *  head.s contains the 32-bit startup code.
 *
 * NOTE!!! Startup happens at absolute address 0x00000000, which is also where
 * the page directory will exist. The startup code will be overwritten by
 * the page directory.
 */
.text
.globl _idt,_gdt,_pg_dir,_tmp_floppy_area
_pg_dir:
startup_32:
	# 保护模式下段寄存器里放的是段选择子，CPU 用它去 GDT 取描述符，地址按描述符里的基址加偏移计算，不再把段寄存器的值左移 4 位
	# 这里将各个 DS、ES、FS、GS 段寄存器的值设置为段选择子 0x10，即 setup.s 中设置的 GDT 中的数据段描述符
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	mov %ax,%fs
	mov %ax,%gs
	# lss 从内存里取出一个远指针，同时装入 SS 和指定的偏移寄存器
	# stack_start 的结构体定义为 { long * a = user_stack + PAGE_SIZE>>2; short b = 0x10; }，a 是远指针，b 是段选择子
	# 这里将 stack_start 的 long * a 指针装入 ESP，同时将 SS 设置为段选择子 0x10
	# 这行用的 user_stack 只是启动时的临时栈，名字指的是它后来会变成任务 0 的用户态栈，而不是进程自己的内核栈
	lss _stack_start,%esp
	# 设置 IDT
	call setup_idt
	# 设置 GDT
	call setup_gdt
	# 更新完 GDT 后，更新所有的段寄存器，重新加载 DS、ES、FS、GS，CS 可以沿用原来的，原因有：
	/*
	 * 为什么 reload 其他段寄存器:
	 * 段寄存器装载选择子时，会把对应描述符的内容（base/limit/属性）缓存到不可见的影子寄存器里。
	 * lgdt 只改 GDTR，不会更新已有段寄存器里缓存的内容。
	 *
	 * 为什么不用 reload CS:
	 * 注释说“CS 已在 setup_gdt 中重新装载”，其实 setup_gdt 只有 lgdt 一条指令，
	 * 并没有真正 reload CS（这条注释是历史遗留，不准确）。
	 * 不 reload 也安全的原因有两点：
	 * - 选择子 0x08 在新 GDT 里依然有效，且同样是 base=0、32 位代码段；
	 * - CS 缓存中的旧 limit 是 8MB，而内核代码始终在低 1MB 内执行，8MB 足够用，不会越界。
	 */
	movl $0x10,%eax		# reload all the segment registers
	mov %ax,%ds		# after changing gdt. CS was already
	mov %ax,%es		# reloaded in 'setup_gdt'
	mov %ax,%fs
	mov %ax,%gs
	lss _stack_start,%esp
	/*
	 * - A20 关 → 读 1MB 被改写成读 0，读回来的正是刚写进去的 eax → 相等 → 判定 A20 未开
	 * - A20 开 → 读 1MB 是真实内存，内容与 eax 无关 → 不等 → 通过
	 */
	xorl %eax,%eax
1:	incl %eax		# check that A20 really IS enabled
	movl %eax,0x000000	# loop forever if it isn't
	cmpl %eax,0x100000
	je 1b
/*
 * NOTE! 486 should set bit 16, to check for write-protect in supervisor
 * mode. Then it would be unnecessary with the "verify_area()"-calls.
 * 486 users probably want to set the NE (#5) bit also, so as to use
 * int 16 for math errors.
 */
	movl %cr0,%eax		# check math chip
	andl $0x80000011,%eax	# Save PG,PE,ET（分页使能、保护模式使能、协处理器类型（387 为 1））
/* "orl $0x10020,%eax" here for 486 might be good */
	orl $2,%eax		# set MP
	movl %eax,%cr0
	call check_x87
	# 在这里之前，分页未开、保护模式开
	jmp after_page_tables

/*
 * We depend on ET to be correct. This checks for 287/387.
 */
check_x87:
	fninit
	fstsw %ax
	cmpb $0,%al
	je 1f			/* no coprocessor: have to set bits */
	movl %cr0,%eax
	xorl $6,%eax		/* reset MP, set EM */
	movl %eax,%cr0
	ret
.align 2
1:	.byte 0xDB,0xE4		/* fsetpm for 287, ignored by 387 */
	ret

/*
 *  setup_idt
 *
 *  sets up a idt with 256 entries pointing to
 *  ignore_int, interrupt gates. It then loads
 *  idt. Everything that wants to install itself
 *  in the idt-table may do so themselves. Interrupts
 *  are enabled elsewhere, when we can be relatively
 *  sure everything is ok. This routine will be over-
 *  written by the page tables.
 */
 # 设置 IDT，所有中断向量都指向 ignore_int（意味所有中断都有这个 routine 来处理）
 # 之后会被真正的中断处理程序替换
setup_idt:
	# 设置 IDT 表项
	lea ignore_int,%edx
	movl $0x00080000,%eax
	movw %dx,%ax		/* selector = 0x0008 = cs */
	movw $0x8E00,%dx	/* interrupt gate - dpl=0, present */

	# 循环 256 次，设置 256 个中断向量表项为上述设置的内容
	lea _idt,%edi
	mov $256,%ecx
rp_sidt:
	movl %eax,(%edi)
	movl %edx,4(%edi)
	addl $8,%edi
	dec %ecx
	jne rp_sidt
	lidt idt_descr
	ret

/*
 *  setup_gdt
 *
 *  This routines sets up a new gdt and loads it.
 *  Only two entries are currently built, the same
 *  ones that were built in init.s. The routine
 *  is VERY complicated at two whole lines, so this
 *  rather long comment is certainly needed :-).
 *  This routine will be overwritten by the page tables.
 */
# 将 GDTR 寄存器的值设置为 gdt_descr 的内容，gdt_descr 里存放了 GDT 的基址和界限
setup_gdt:
	lgdt gdt_descr
	ret

/*
 * I put the kernel page tables right after the page directory,
 * using 4 of them to span 16 Mb of physical memory. People with
 * more than 16MB will have to expand this.
 */
.org 0x1000
pg0:

.org 0x2000
pg1:

.org 0x3000
pg2:

.org 0x4000
pg3:

.org 0x5000
/*
 * tmp_floppy_area is used by the floppy-driver when DMA cannot
 * reach to a buffer-block. It needs to be aligned, so that it isn't
 * on a 64kB border.
 */
_tmp_floppy_area:
	.fill 1024,1,0

after_page_tables:
	# 构造伪栈帧，使得 setup_paging 返回后，栈顶的返回地址是 main 函数，main 的参数是 0、0、0
	# main 的返回地址是 L6，这是不应该发生的，所以代码使 kernel 陷入死循环

	/*
	 * after_page_tables
	 *
	 * 用 jmp 进入 setup_paging，栈上没有返回地址，而它的 ret 只会盲目
	 * 弹出**栈顶**送进 EIP。所以这里先手工伪造一个 "调用 main" 的栈帧：
	 *
	 *   栈顶 ← $_main   给 setup_paging 的 ret 用，弹走即跳入 main
	 *          $L6      给 main 的"返回地址"，仅作保险（main 结尾走 _exit(0)，不会返回）
	 *          $0 $0 $0 main 的"参数"，main 声明为 void main(void)，实际不读取
	 *
	 * 严格说来只需要 pushl $_main 一条，其余是让栈帧形式完整的填充
	 * 这样 setup_paging 建完页表 ret 之后，CPU 就跳进 C 的 main，完成汇编到 C 的交接
 	 */
	pushl $0		# These are the parameters to main :-)
	pushl $0
	pushl $0
	pushl $L6		# return address for main, if it decides to.
	pushl $_main
	jmp setup_paging
L6:
	jmp L6			# main should never return here, but
				# just in case, we know what happens.

/* This is the default interrupt "handler" :-) */
# 这是暂时默认兜底的中断处理程序，保存寄存器、打印 “Unknown interrupt”、恢复、iret
# 之后会被 trap_init() 等替换成真正的处理程序
int_msg:
	.asciz "Unknown interrupt\n\r"
.align 2
ignore_int:
	pushl %eax
	pushl %ecx
	pushl %edx
	push %ds
	push %es
	push %fs
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	mov %ax,%fs
	pushl $int_msg
	call _printk
	popl %eax
	pop %fs
	pop %es
	pop %ds
	popl %edx
	popl %ecx
	popl %eax
	iret


/*
 * Setup_paging
 *
 * This routine sets up paging by setting the page bit
 * in cr0. The page tables are set up, identity-mapping
 * the first 16MB. The pager assumes that no illegal
 * addresses are produced (ie >4Mb on a 4Mb machine).
 *
 * NOTE! Although all physical memory should be identity
 * mapped by this routine, only the kernel page functions
 * use the >1Mb addresses directly. All "normal" functions
 * use just the lower 1Mb, or the local data space, which
 * will be mapped to some other place - mm keeps track of
 * that.
 *
 * For those with more memory than 16 Mb - tough luck. I've
 * not got it, why should you :-) The source is here. Change
 * it. (Seriously - it shouldn't be too difficult. Mostly
 * change some constants etc. I left it at 16Mb, as my machine
 * even cannot be extended past that (ok, but it was cheap :-)
 * I've tried to show which constants to change by having
 * some kind of marker at them (search for "16Mb"), but I
 * won't guarantee that's all :-( )
 */
.align 2
setup_paging:
	# 清空 5 页：把 0x0000~0x4FFF（页目录 + 4 张页表，共 20KB）全写 0
	movl $1024*5,%ecx		/* 5 pages - pg_dir+4 page tables */
	xorl %eax,%eax
	xorl %edi,%edi			/* pg_dir is at 0x000 */
	cld;rep;stosl
	# 填页目录前 4 项：让 PDE[0..3] 依次指向 pg0~pg3。+7 = P=1、R/W=1、U/S=1
	# 这样线性地址 0~16MB 分给 4 张页表，每张管 4MB
	movl $pg0+7,_pg_dir		/* set present bit/user r/w */
	movl $pg1+7,_pg_dir+4		/*  --------- " " --------- */
	movl $pg2+7,_pg_dir+8		/*  --------- " " --------- */
	movl $pg3+7,_pg_dir+12		/*  --------- " " --------- */
	# ===============================================================
	# 反向填 4 张页表共 4096 个 PTE, 把 4096 项填成「线性 0 → 物理 0、线性 4K → 物理 4K ……」的恒等映射，共 16MB
	movl $pg3+4092,%edi
	movl $0xfff007,%eax		/*  16Mb - 4096 + 7 (r/w user,p) */
	std
1:	stosl			/* fill pages backwards - more efficient :-) */
	subl $0x1000,%eax
	jge 1b
	# ===============================================================
	# CR3 = 0，页目录基址就是物理地址 0
	xorl %eax,%eax		/* pg_dir is at 0x0000 */
	movl %eax,%cr3		/* cr3 - page directory start */
	# 读 CR0，置 bit31 PG=1，写回 —— 分页此刻生效
	movl %cr0,%eax
	orl $0x80000000,%eax
	movl %eax,%cr0		/* set paging (PG) bit */
	# 跳到 main（通过伪栈帧）
	ret			/* this also flushes prefetch-queue */

.align 2
.word 0
idt_descr:
	.word 256*8-1		# idt contains 256 entries
	.long _idt
.align 2
.word 0
gdt_descr:
	# GDT 表界限为 2048 字节，表示 256 个 GDT 项，每个 GDT 项占 8 字节
	.word 256*8-1		# so does gdt (not that that's any
	# GDT 表基址指向标签 gdt 所在的物理地址
	.long _gdt		# magic number, but it works for me :^)

	.align 3
_idt:	.fill 256,8,0		# idt is uninitialized

# 真正的 GDT 表
_gdt:	.quad 0x0000000000000000	/* NULL descriptor */
	/* 
	 * base = 0x00000000，limit = 0x00FFF，G=1 → 实际大小 = 0xFFF×4K + 0xFFF = 16MB − 1
	 * access 0x9a = 1001_1010 → P=1, DPL=0, S=1, E=1, RW=1, A=0 → ring 0 的代码段，可读可执行
	 * flags 0xc0 = 1100_0000 → G=1, D/B=1 → 4KB 粒度、32 位段 
	 */
	.quad 0x00c09a0000000fff	/* 16Mb */
	/* 
	 * base = 0x00000000，limit = 0x00FFF，G=1 → 实际大小 = 0xFFF×4K + 0xFFF = 16MB − 1
	 * access 0x92 = 1001_0010 → P=1, DPL=0, S=1, E=0, RW=1, A=0 → ring 0 的数据段，可读可写
	 * flags 0xc0 = 1100_0000 → G=1, D/B=1 → 4KB 粒度、32 位段 
	 */
	.quad 0x00c0920000000fff	/* 16Mb */
	.quad 0x0000000000000000	/* TEMPORARY - don't use */
	.fill 252,8,0			/* space for LDT's and TSS's etc */

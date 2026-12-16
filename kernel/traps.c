/*
 *  linux/kernel/traps.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * 'Traps.c' handles hardware traps and faults after we have saved some
 * state in 'asm.s'. Currently mostly a debugging-aid, will be extended
 * to mainly kill the offending process (probably by giving it a signal,
 * but possibly by killing it outright if necessary).
 */
#include <string.h>

#include <linux/head.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>
#include <asm/segment.h>
#include <asm/io.h>

#define get_seg_byte(seg,addr) ({ \
register char __res; \
__asm__("push %%fs;mov %%ax,%%fs;movb %%fs:%2,%%al;pop %%fs" \
	:"=a" (__res):"0" (seg),"m" (*(addr))); \
__res;})

#define get_seg_long(seg,addr) ({ \
register unsigned long __res; \
__asm__("push %%fs;mov %%ax,%%fs;movl %%fs:%2,%%eax;pop %%fs" \
	:"=a" (__res):"0" (seg),"m" (*(addr))); \
__res;})

#define _fs() ({ \
register unsigned short __res; \
__asm__("mov %%fs,%%ax":"=a" (__res):); \
__res;})

int do_exit(long code);

void page_exception(void);

void divide_error(void);
void debug(void);
void nmi(void);
void int3(void);
void overflow(void);
void bounds(void);
void invalid_op(void);
void device_not_available(void);
void double_fault(void);
void coprocessor_segment_overrun(void);
void invalid_TSS(void);
void segment_not_present(void);
void stack_segment(void);
void general_protection(void);
void page_fault(void);
void coprocessor_error(void);
void reserved(void);
void parallel_interrupt(void);
void irq13(void);

static void die(char * str,long esp_ptr,long nr)
{
	long * esp = (long *) esp_ptr;
	int i;

	printk("%s: %04x\n\r",str,nr&0xffff);
	printk("EIP:\t%04x:%p\nEFLAGS:\t%p\nESP:\t%04x:%p\n",
		esp[1],esp[0],esp[2],esp[4],esp[3]);
	printk("fs: %04x\n",_fs());
	printk("base: %p, limit: %p\n",get_base(current->ldt[1]),get_limit(0x17));
	if (esp[4] == 0x17) {
		printk("Stack: ");
		for (i=0;i<4;i++)
			printk("%p ",get_seg_long(0x17,i+(long *)esp[3]));
		printk("\n");
	}
	str(i);
	printk("Pid: %d, process nr: %d\n\r",current->pid,0xffff & i);
	for(i=0;i<10;i++)
		printk("%02x ",0xff & get_seg_byte(esp[1],(i+(char *)esp[0])));
	printk("\n\r");
	do_exit(11);		/* play segment exception */
}

void do_double_fault(long esp, long error_code)
{
	die("double fault",esp,error_code);
}

void do_general_protection(long esp, long error_code)
{
	die("general protection",esp,error_code);
}

void do_divide_error(long esp, long error_code)
{
	die("divide error",esp,error_code);
}

void do_int3(long * esp, long error_code,
		long fs,long es,long ds,
		long ebp,long esi,long edi,
		long edx,long ecx,long ebx,long eax)
{
	int tr;

	__asm__("str %%ax":"=a" (tr):"0" (0));
	printk("eax\t\tebx\t\tecx\t\tedx\n\r%8x\t%8x\t%8x\t%8x\n\r",
		eax,ebx,ecx,edx);
	printk("esi\t\tedi\t\tebp\t\tesp\n\r%8x\t%8x\t%8x\t%8x\n\r",
		esi,edi,ebp,(long) esp);
	printk("\n\rds\tes\tfs\ttr\n\r%4x\t%4x\t%4x\t%4x\n\r",
		ds,es,fs,tr);
	printk("EIP: %8x   CS: %4x  EFLAGS: %8x\n\r",esp[0],esp[1],esp[2]);
}

void do_nmi(long esp, long error_code)
{
	die("nmi",esp,error_code);
}

void do_debug(long esp, long error_code)
{
	die("debug",esp,error_code);
}

void do_overflow(long esp, long error_code)
{
	die("overflow",esp,error_code);
}

void do_bounds(long esp, long error_code)
{
	die("bounds",esp,error_code);
}

void do_invalid_op(long esp, long error_code)
{
	die("invalid operand",esp,error_code);
}

void do_device_not_available(long esp, long error_code)
{
	die("device not available",esp,error_code);
}

void do_coprocessor_segment_overrun(long esp, long error_code)
{
	die("coprocessor segment overrun",esp,error_code);
}

void do_invalid_TSS(long esp,long error_code)
{
	die("invalid TSS",esp,error_code);
}

void do_segment_not_present(long esp,long error_code)
{
	die("segment not present",esp,error_code);
}

void do_stack_segment(long esp,long error_code)
{
	die("stack segment",esp,error_code);
}

void do_coprocessor_error(long esp, long error_code)
{
	if (last_task_used_math != current)
		return;
	die("coprocessor error",esp,error_code);
}

void do_reserved(long esp, long error_code)
{
	die("reserved (15,17-47) error",esp,error_code);
}

/*
 * 往 IDT 中设置异常 0～47 的 idt 表项
 * idt 表项的格式如下（每项 8 字节）：
 *
 *   字节 0-1 : offset 15:0    处理程序入口地址低 16 位
 *   字节 2-3 : selector       代码段选择子（此处恒为 0x0008，即内核代码段）
 *   字节 4   : 保留           必须为 0
 *   字节 5   : type_attr      属性字节：
 *                               bit7    P     1=描述符有效
 *                               bit6-5  DPL   0~3，允许用 int n 触发的最低特权级
 *                               bit4    S     必须为 0（0=系统段/门，与 GDT 的段描述符相反）
 *                               bit3-0  Type  1110=32 位中断门，1111=32 位陷阱门
 *   字节 6-7 : offset 31:16   处理程序入口地址高 16 位
 *
 * 三个宏对应的 16 位属性字段（偏移 4-5 = 保留字节 0x00 + 属性字节 type_attr）：
 *   set_intr_gate   0x8E00  属性字节 0x8E：32 位中断门，DPL=0，进入时自动清 IF
 *   set_trap_gate   0x8F00  属性字节 0x8F：32 位陷阱门，DPL=0，进入时不清 IF
 *   set_system_gate 0xEF00  属性字节 0xEF：32 位陷阱门，DPL=3，允许用户态用 int n 触发
 *
 * （32 位中断/陷阱门：目标为 32 位代码段，进 32 位内核）
 */
void trap_init(void)
{
	int i;
	/* 0～16 是 CPU 异常，异常号由 Intel x86 架构规定 */
	set_trap_gate(0,&divide_error);										// DIV/IDIV 除零或商溢出
	set_trap_gate(1,&debug);											// TF 单步、调试寄存器、int1
	set_trap_gate(2,&nmi);												// 外部非屏蔽中断（硬件）
	set_system_gate(3,&int3);	/* int3-5 can be called from all */		// int3 断点指令
	set_system_gate(4,&overflow);										// OF 溢出指令
	set_system_gate(5,&bounds);											// BOUND 检查数组下标越界
	set_trap_gate(6,&invalid_op);										// 非法/未定义指令
	set_trap_gate(7,&device_not_available);								// 无数学协处理器或协处理器不可用
	set_trap_gate(8,&double_fault);										// 处理异常过程中又出异常
	set_trap_gate(9,&coprocessor_segment_overrun);						// 386 起已废弃，保留
	set_trap_gate(10,&invalid_TSS);										// TSS 描述符非法/不可用
	set_trap_gate(11,&segment_not_present);								// 段描述符 P=0
	set_trap_gate(12,&stack_segment);									// 栈段越界或不可访问
	set_trap_gate(13,&general_protection);								// 各种保护违例（段/权限/选择子）
	set_trap_gate(14,&page_fault);										// 页不存在或写只读页
	set_trap_gate(15,&reserved);										// 保留未用
	set_trap_gate(16,&coprocessor_error);								// 浮点指令出错（FWAIT 时报）
	/* 17～47 是保留的中断处理程序 */
	for (i=17;i<48;i++)
		set_trap_gate(i,&reserved);
	/*
	 * 387 是独立浮点芯片，它出错时不会立刻打断主 CPU，而是通过 FERR# 引脚锁存错误，主 CPU 要等到下次执行 FWAIT 才发现。
	 * 历史缘故，PC/AT 主板把 FERR# 接到 8259 从片的 IRQ13；而 IRQ13 又必须经主片 IRQ2 级联才能送到 CPU，所以两片中断屏蔽都要解除。
	 * FERR# 不会自己消失，内核要往 0xF0 端口写一下才能清掉锁存；否则 387 会卡在错误态，主 CPU 执行下一条 FWAIT 时永不返回。
	 * 因此 set_trap_gate(45,&irq13) 装中断处理程序，两行 outb 分别解除主片 IRQ2 和从片 IRQ13 的屏蔽。
	 * 486 之后 CPU 有了 CR0.NE，浮点错误改走 #MF 异常，就不需要这条外部通路了。
	 */
	set_trap_gate(45,&irq13);		// 异常号 45 = 0x2D = IRQ13 → 协处理器错误
	outb_p(inb_p(0x21)&0xfb,0x21);	// 解除主片 8259A 的 IRQ2（级联从片）中断屏蔽
	outb(inb_p(0xA1)&0xdf,0xA1);	// 解除从片 8259A 的 IRQ13（协处理器）中断屏蔽
	/*
	 * set_trap_gate(39,&parallel_interrupt)：IRQ7 既接并口，又是 8259 产生伪中断时唯一会上报的向量，
	 * 所以内核必须给 IRQ7 准备一个只发 EOI 就返回的处理程序，免得这种凭空出现的中断落进 reserved。
	 */
	set_trap_gate(39,&parallel_interrupt);


	/*
	 * 8259A 是 Intel 的可编程中断控制器（PIC），
	 * 作用是把多路外设中断排队、定优先级，再转成一个中断信号送给 CPU
	 * PC/AT 用两片级联：主片接 IRQ0~7，从片接 IRQ8~15，从片的输出接到主片的 IRQ2 上
	 * 
	 * IRQ0 定时器 ─┐
	   IRQ1 键盘   ─┤
	   IRQ2 ←── 从片 (IRQ8~15：IRQ13 协处理器、IRQ14 硬盘…)
	   IRQ3 串口2  ─┤
	   IRQ4 串口1  ─┤
	   IRQ6 软驱   ─┤
	   IRQ7 并口   ─┘
			↓
		CPU 的 INTR
	*/
}

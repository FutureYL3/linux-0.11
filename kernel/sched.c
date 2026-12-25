/*
 *  linux/kernel/sched.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * 'sched.c' is the main kernel file. It contains scheduling primitives
 * (sleep_on, wakeup, schedule etc) as well as a number of simple system
 * call functions (type getpid(), which just extracts a field from
 * current-task
 */
#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/sys.h>
#include <linux/fdreg.h>
#include <asm/system.h>
#include <asm/io.h>
#include <asm/segment.h>

#include <signal.h>

#define _S(nr) (1<<((nr)-1))
#define _BLOCKABLE (~(_S(SIGKILL) | _S(SIGSTOP)))

void show_task(int nr,struct task_struct * p)
{
	int i,j = 4096-sizeof(struct task_struct);

	printk("%d: pid=%d, state=%d, ",nr,p->pid,p->state);
	i=0;
	while (i<j && !((char *)(p+1))[i])
		i++;
	printk("%d (of %d) chars free in kernel stack\n\r",i,j);
}

void show_stat(void)
{
	int i;

	for (i=0;i<NR_TASKS;i++)
		if (task[i])
			show_task(i,task[i]);
}

#define LATCH (1193180/HZ)

extern void mem_use(void);

extern int timer_interrupt(void);
extern int system_call(void);

union task_union {
	struct task_struct task;
	char stack[PAGE_SIZE];
};

static union task_union init_task = {INIT_TASK,};

long volatile jiffies=0;
long startup_time=0;
struct task_struct *current = &(init_task.task);
struct task_struct *last_task_used_math = NULL;

struct task_struct * task[NR_TASKS] = {&(init_task.task), };

long user_stack [ PAGE_SIZE>>2 ] ;

struct {
	long * a;
	short b;
	} stack_start = { & user_stack [PAGE_SIZE>>2] , 0x10 };
/*
 *  'math_state_restore()' saves the current math information in the
 * old math state array, and gets the new ones from the current task
 */
void math_state_restore()
{
	if (last_task_used_math == current)
		return;
	__asm__("fwait");
	if (last_task_used_math) {
		__asm__("fnsave %0"::"m" (last_task_used_math->tss.i387));
	}
	last_task_used_math=current;
	if (current->used_math) {
		__asm__("frstor %0"::"m" (current->tss.i387));
	} else {
		__asm__("fninit"::);
		current->used_math=1;
	}
}

/*
 *  'schedule()' is the scheduler function. This is GOOD CODE! There
 * probably won't be any reason to change this, as it should work well
 * in all circumstances (ie gives IO-bound processes good response etc).
 * The one thing you might take a look at is the signal-handler code here.
 *
 *   NOTE!!  Task 0 is the 'idle' task, which gets called when no other
 * tasks can run. It can not be killed, and it cannot sleep. The 'state'
 * information in task[0] is never used.
 *
 * schedule() —— 进程调度器
 *
 * 作用：挑一个 TASK_RUNNING 且时间片(counter)最大的任务运行，做一次任务切换
 * （switch_to(next) 是硬件任务切换，经 TSS 切走/恢复现场）。
 * 调用者：sleep_on/interruptible_sleep_on/sys_pause/sys_waitpid 等主动让出、
 *         do_timer 时钟中断时间片用完、_system_call 的 reschedule、
 *         do_exit/release 等。
 *
 * 流程分两步：
 *   1. “预处理”：扫描 task[63..1]，给到期的 alarm 置 SIGALRM 信号，
 *      并把“可中断睡眠中、且有未阻塞信号”的任务改成可运行。
 *   2. “真正调度”：在所有 TASK_RUNNING 的任务里选 counter 最大的；
 *      如果所有可运行任务的 counter 都用光了（<=0），按
 *      counter = counter/2 + priority 重新分配时间片后再选一遍。
 *      一个可运行任务都没有时，选 task[0]（idle 任务）空转。
 *
 * 注意：task[0] 是 idle，不参与上面的扫描（循环到 task[1] 为止），
 * 只有“没有别的任务可运行”时才会被默认选中；它不能被杀死也不能睡眠。
 */
void schedule(void)
{
	int i,next,c;
	struct task_struct ** p;

/* check alarm, wake up any interruptible tasks that have got a signal */

	// 【第一步】遍历 task[63]..task[1]（不含 task[0]），预处理闹钟与信号
	for(p = &LAST_TASK ; p > &FIRST_TASK ; --p)
		if (*p) {
			// 闹钟到点（alarm < jiffies）：置 SIGALRM 信号位，清 alarm
			if ((*p)->alarm && (*p)->alarm < jiffies) {
					(*p)->signal |= (1<<(SIGALRM-1));
					(*p)->alarm = 0;
				}
			// 有“未被阻塞”的待处理信号，且任务处于可中断睡眠 → 唤醒为可运行
			// （_BLOCKABLE = ~(SIGKILL|SIGSTOP)，即可被阻塞的那批信号；
			//   blocked 是当前被屏蔽的位图；(_BLOCKABLE & blocked) 是被屏蔽的位，
			//   对其取反后与 signal 相与，剩下的是“可送达且未被屏蔽”的信号）
			if (((*p)->signal & ~(_BLOCKABLE & (*p)->blocked)) &&
			(*p)->state==TASK_INTERRUPTIBLE)
				(*p)->state=TASK_RUNNING;
		}

/* this is the scheduler proper: */

	// 【第二步】选一个任务运行。外层 while(1) 用于“时间片全用光时重分配后再选”
	while (1) {
		c = -1;				// 当前最优的 counter 值，初始设 -1（比任何 counter 小）
		next = 0;            // 没有可运行任务时默认选 task[0]（idle 任务）
		i = NR_TASKS;		// 从 task[63] 开始往前扫
		p = &task[NR_TASKS];
		// 从 task[63] 往回扫到 task[1]，挑 state==RUNNING 且 counter 最大的
		while (--i) {		// i 每次减 1（63..1），对应 task[63]..task[1]
			if (!*--p)		// 空槽位跳过
				continue;
			if ((*p)->state == TASK_RUNNING && (*p)->counter > c)
				c = (*p)->counter, next = i;	// 记录更优者：counter 与下标
		}
		// c>0：找到了有剩余时间片的可运行任务 → 跳出循环切换
		// c==-1：没有任何 RUNNING 任务 → next 仍为 0，选 idle(task[0])
		if (c) break;
		// 走到这里说明 c==0：所有可运行任务的 counter 都已耗尽，重新分配时间片
		// 公式：新 counter = 旧 counter/2 + priority
		// （旧 counter/2 让之前没用完的人保留一部分，priority 给高优先级更多份额）
		for(p = &LAST_TASK ; p > &FIRST_TASK ; --p)
			if (*p)
				(*p)->counter = ((*p)->counter >> 1) +
						(*p)->priority;
	}
	switch_to(next);         // 硬件任务切换（经 TSS）到选中的任务
}

int sys_pause(void)
{
	current->state = TASK_INTERRUPTIBLE;	// 当前任务进入可中断睡眠
	schedule();	// 让出 CPU，重新调度
	return 0;
}

/*
 * sleep_on(p)
 *
 * 让当前任务在“等待队列”上睡眠（不可中断睡眠）。p 是一个“队列头指针”，
 * 0.11 里没有正规的等待队列结构，而是靠局部变量 tmp 在栈上把等待者串成
 * 一条“隐式链”：
 *   *p 指向最后一个来睡的任务（队首），每个任务在自己的栈帧里留着 tmp，
 *   tmp 指向它睡之前队首的那个任务（也就是比它先睡的那一个）。
 *   先睡的 A：*p=A，tmp=NULL；后来的 B：*p=B，B 的 tmp=A。
 * 具体做法：
 *   1. tmp = *p（记住原来的队首），*p = current（把自己压到队首）；
 *   2. 把自己状态置 TASK_UNINTERRUPTIBLE，调 schedule() 让出 CPU；
 *   3. 被唤醒（schedule 返回到这里）后，把 tmp 也置为可运行(0)。于是 A
 *      被 B 唤醒，A 再唤醒自己 tmp 里的更早等待者……逐级传递，最终整条链
 *      上的任务都会被唤醒——这是“惊群”式的唤醒：大家醒来后各自再检查条件、
 *      决定是否继续睡。
 * 注意：不可中断——即使收到信号也不会提前醒来（适合等磁盘 I/O 这类必须等完的场合）。
 * task[0]（idle 任务）不允许睡眠，否则 panic。
 */
void sleep_on(struct task_struct **p)
{
	struct task_struct *tmp;

	if (!p)							// 队列头指针为 NULL，直接返回
		return;
	if (current == &(init_task.task))	// 任务 0 不能睡（它是空闲任务，睡了系统就停了）
		panic("task[0] trying to sleep");
	tmp = *p;						// 记住原先的队首
	*p = current;					// 把自己压到队首
	current->state = TASK_UNINTERRUPTIBLE;	// 置为不可中断睡眠状态
	schedule();						// 让出 CPU，等待被唤醒
	if (tmp)						// 唤醒后，把原来排在队首的那个任务也置为可运行
		tmp->state=0;				// （依次传递，把所有等待者都唤醒）
									// ↑ 这也意味着这种等待方式是“惊群”：一个 wake_up
									//   会把整条链上的所有等待者都叫醒，大家醒来各自再检查条件
}

/*
 * interruptible_sleep_on(p)
 *
 * 与 sleep_on 类似，但设置的是“可中断睡眠”（TASK_INTERRUPTIBLE）——
 * 收到信号时可以由 schedule 逻辑把它唤醒（见 schedule 开头扫 signal 的代码）。
 * 因为可能被信号提前唤醒，醒来后要再看一遍队列：若队列里已经有新来的任务
 * （*p != current），说明自己是“被抢占”的，得把自己的状态改回可运行、
 * 让位给别人，然后 goto repeat 重新睡下去——直到轮到自己位于队首才真正返回。
 * 返回前把 *p 置空、并唤醒旧队首 tmp。
 */
void interruptible_sleep_on(struct task_struct **p)
{
	struct task_struct *tmp;

	if (!p)
		return;
	if (current == &init_task.task)
		panic("task[0] trying to sleep");
	tmp=*p;						// 记住原队首
	*p=current;					// 自己压到队首
repeat:	current->state = TASK_INTERRUPTIBLE;	// 可中断睡眠
	schedule();					// 让出 CPU
	// 醒来后：如果队首已经不是自己（又有后来的任务压在上面，或已被别人处理），
	// 说明还排在别人后面，要把新队首唤醒并重新睡
	if (*p && *p != current) {
		(**p).state=0;			// 唤醒新队首
		goto repeat;
	}
	*p=NULL;					// 轮到自己了：清空队列头
	if (tmp)					// 把之前排在后面的旧队首也唤醒
		tmp->state=0;
}

/*
 * wake_up(p)
 *
 * 唤醒队列 *p 上的等待者。0.11 的等待链是“隐式”的（靠每个 sleep_on 调用者
 * 留在自己栈帧里的 tmp 串起来），所以这里只能看到队首一个任务：
 *   1. (**p).state = 0：把队首任务置为 TASK_RUNNING，让它能被 schedule 选中；
 *   2. *p = NULL：把队列头清空（这个队列此时“没人等”了）。
 * 注意：只叫醒队首一个，其余的人由被叫醒者在 sleep_on() 里执行
 *       “tmp->state = 0”沿链逐级唤醒 —— 也就是所谓的“惊群”：整条链上
 *       的人都醒，醒来后再各自检查条件，不满足的重新睡。
 * 调用者不需要预先判断 p 是否为空——函数内部已判空。
 */
void wake_up(struct task_struct **p)
{
	if (p && *p) {				// 队列头指针存在且队里确实有人
		(**p).state=0;			// 唤醒队首任务（状态改回 TASK_RUNNING）
		*p=NULL;				// 清空队列头，表示该队列已空
	}
}

/*
 * OK, here are some floppy things that shouldn't be in the kernel
 * proper. They are here because the floppy needs a timer, and this
 * was the easiest way of doing it.
 */
static struct task_struct * wait_motor[4] = {NULL,NULL,NULL,NULL};
static int  mon_timer[4]={0,0,0,0};
static int moff_timer[4]={0,0,0,0};
unsigned char current_DOR = 0x0C;

int ticks_to_floppy_on(unsigned int nr)
{
	extern unsigned char selected;
	unsigned char mask = 0x10 << nr;

	if (nr>3)
		panic("floppy_on: nr>3");
	moff_timer[nr]=10000;		/* 100 s = very big :-) */
	cli();				/* use floppy_off to turn it off */
	mask |= current_DOR;
	if (!selected) {
		mask &= 0xFC;
		mask |= nr;
	}
	if (mask != current_DOR) {
		outb(mask,FD_DOR);
		if ((mask ^ current_DOR) & 0xf0)
			mon_timer[nr] = HZ/2;
		else if (mon_timer[nr] < 2)
			mon_timer[nr] = 2;
		current_DOR = mask;
	}
	sti();
	return mon_timer[nr];
}

void floppy_on(unsigned int nr)
{
	cli();
	while (ticks_to_floppy_on(nr))
		sleep_on(nr+wait_motor);
	sti();
}

void floppy_off(unsigned int nr)
{
	moff_timer[nr]=3*HZ;
}

void do_floppy_timer(void)
{
	int i;
	unsigned char mask = 0x10;

	for (i=0 ; i<4 ; i++,mask <<= 1) {
		if (!(mask & current_DOR))
			continue;
		if (mon_timer[i]) {
			if (!--mon_timer[i])
				wake_up(i+wait_motor);
		} else if (!moff_timer[i]) {
			current_DOR &= ~mask;
			outb(current_DOR,FD_DOR);
		} else
			moff_timer[i]--;
	}
}

#define TIME_REQUESTS 64

static struct timer_list {
	long jiffies;
	void (*fn)();
	struct timer_list * next;
} timer_list[TIME_REQUESTS], * next_timer = NULL;

void add_timer(long jiffies, void (*fn)(void))
{
	struct timer_list * p;

	if (!fn)
		return;
	cli();
	if (jiffies <= 0)
		(fn)();
	else {
		for (p = timer_list ; p < timer_list + TIME_REQUESTS ; p++)
			if (!p->fn)
				break;
		if (p >= timer_list + TIME_REQUESTS)
			panic("No more time requests free");
		p->fn = fn;
		p->jiffies = jiffies;
		p->next = next_timer;
		next_timer = p;
		while (p->next && p->next->jiffies < p->jiffies) {
			p->jiffies -= p->next->jiffies;
			fn = p->fn;
			p->fn = p->next->fn;
			p->next->fn = fn;
			jiffies = p->jiffies;
			p->jiffies = p->next->jiffies;
			p->next->jiffies = jiffies;
			p = p->next;
		}
	}
	sti();
}

void do_timer(long cpl)
{
	extern int beepcount;
	extern void sysbeepstop(void);

	if (beepcount)
		if (!--beepcount)
			sysbeepstop();

	if (cpl)
		current->utime++;
	else
		current->stime++;

	if (next_timer) {
		next_timer->jiffies--;
		while (next_timer && next_timer->jiffies <= 0) {
			void (*fn)(void);
			
			fn = next_timer->fn;
			next_timer->fn = NULL;
			next_timer = next_timer->next;
			(fn)();
		}
	}
	if (current_DOR & 0xf0)
		do_floppy_timer();
	if ((--current->counter)>0) return;
	current->counter=0;
	if (!cpl) return;
	schedule();
}

int sys_alarm(long seconds)
{
	int old = current->alarm;

	if (old)
		old = (old - jiffies) / HZ;
	current->alarm = (seconds>0)?(jiffies+HZ*seconds):0;
	return (old);
}

int sys_getpid(void)
{
	return current->pid;
}

int sys_getppid(void)
{
	return current->father;
}

int sys_getuid(void)
{
	return current->uid;
}

int sys_geteuid(void)
{
	return current->euid;
}

int sys_getgid(void)
{
	return current->gid;
}

int sys_getegid(void)
{
	return current->egid;
}

int sys_nice(long increment)
{
	if (current->priority-increment>0)
		current->priority -= increment;
	return 0;
}

/*
 * GDT 表与 TSS、LDT 描述符的关系：
 * GDT（全局描述符表，256 项）
 * ├─ [0] 空
 * ├─ [1] 内核代码段 (选择子 0x08)
 * ├─ [2] 内核数据段 (选择子 0x10)
 * ├─ [3] 临时
 * ├─ [4] 任务0 的 TSS 描述符 ──► init_task.task.tss（104 字节结构）
 * ├─ [5] 任务0 的 LDT 描述符 ──► init_task.task.ldt[3]（每任务私有的段表）
 * ├─ [6] 任务1 的 TSS 描述符
 * ├─ [7] 任务1 的 LDT 描述符
 * └─ ... 每个任务占 2 项
 */

// TSS：Task State Segment（任务状态段）
// TSS 是 CPU 硬件定义的、保存一个任务运行现场的结构，Linux 0.11 把它嵌在每个 task_struct 里，主要包括：
// 1. 任务运行现场寄存器（EIP、EFLAGS、通用寄存器、段寄存器）：用于上下文切换时保存/恢复任务现场
// 2. 内核栈指针（ESP0、SS0）：用于从用户态切换到内核态时切换到该任务的内核栈
// 3. 任务局部描述符表选择子（LDT）：用于指定该任务的局部描述符表

// LDT：Local Descriptor Table（局部描述符表）
// LDT 是每个任务私有的段描述符表，作用和 GDT 一样（存放代码段、数据段等描述符），区别是 GDT 全局共享，
// 而 LDT 由任务自己拥有、通过 TR 对应的 TSS 中的 ldt 选择子挂接。CPU 用 LDTR 寄存器记住当前 LDT 的基址和长度。
// Linux 0.11 中每个任务的 LDT 只有 3 项：
	/*
	* ldt[0] = 空描述符
	* ldt[1] = 用户代码段（0x9f, 0xc0fa00）→ 基址 0，限长 640KB，ring3，可读可执行
	* ldt[2] = 用户数据段（0x9f, 0xc0f200）→ 基址 0，限长 640KB，ring3，可读可写
	*/
// 为什么需要它？线性地址空间里每个进程的**代码/数据段基址不同**（0.11 给每个进程划不同的线性地址区），
// 而 GDT 是所有任务共享的一张表，不可能给每个任务放一套不同的代码/数据段描述符。所以：
// - GDT 里只放全局的段（内核代码/数据）和每个任务的 TSS、LDT 描述符（各占 1 项）。
// - LDT 里放每个任务专属的用户态代码/数据段，进程 fork 时在 copy_mem 里把 p->ldt[1]、p->ldt[2] 的基址改成新进程的地址空间起点，并通过 set_ldt_desc 把新的 LDT 描述符登记到 GDT。

/*
 * 总结一下：sched_init 做了 7 件事：
 * 1. 校验 sigaction 大小
 * 2. 为任务 0 建立 GDT 中的 TSS/LDT 描述符
 * 3. 初始化 task[] 其余槽位
 * 4. 清 NT 标志
 * 5. 把 TR/LDTR 指向任务 0
 * 6. 把定时器设为 100Hz 并注册并使能时钟中断
 * 7. 注册 0x80 系统调用门
 */
void sched_init(void)
{
	int i;
	struct desc_struct * p;

	if (sizeof(struct sigaction) != 16)
		panic("Struct sigaction MUST be 16 bytes");

	// gdt 是 boot/head.s 定义的 _gdt（256 项）：
	// 0 号空描述符、1 号内核代码段、2 号内核数据段、3 号临时项，之后留给各任务的 TSS/LDT
	// 设置任务 0 的 TSS/LDT 描述符
	set_tss_desc(gdt+FIRST_TSS_ENTRY,&(init_task.task.tss)); // GDT[4] → 任务0 TSS
	set_ldt_desc(gdt+FIRST_LDT_ENTRY,&(init_task.task.ldt)); // GDT[5] → 任务0 LDT
	p = gdt+2+FIRST_TSS_ENTRY; // 跳过任务 0 的 TSS/LDT，清空剩余任务的 TSS/LDT（因为还未存在）
	for(i=1;i<NR_TASKS;i++) {
		task[i] = NULL;
		p->a=p->b=0;	// 清空任务 i 的 TSS
		p++;
		p->a=p->b=0;	// 清空任务 i 的 LDT
		p++;
	}
	/* Clear NT, so that we won't have troubles with that later on */
	// 把 EFLAGS 的 NT（Nested Task，bit 14，0x4000）清零
	// 否则后面 move_to_user_mode() 里的 iret 可能因 NT=1 触发意外的任务返回/切换
	__asm__("pushfl ; andl $0xffffbfff,(%esp) ; popfl");
	//
	ltr(0);  // TR → TSS0（选择子 0x20）
	lldt(0); // LDTR → LDT0（选择子 0x28）
	// 配置 PC 上的 8253/8254 PIT（Programmable Interval Timer，可编程定时/计数器），
	// 目的是让硬件每隔 10ms 产生一次 IRQ0 时钟中断
	outb_p(0x36,0x43);		/* binary, mode 3, LSB/MSB, ch 0 */
	outb_p(LATCH & 0xff , 0x40);	/* LSB */
	outb(LATCH >> 8 , 0x40);	/* MSB */
	// 设置中断向量 0x20（IRQ0）的 handler 为 timer_interrupt 函数
	set_intr_gate(0x20,&timer_interrupt); 
	outb(inb_p(0x21)&~0x01,0x21); // 允许 IRQ0（8259A 主片的 bit0）中断请求
	// 设置中断向量 0x80（系统调用）的 handler 为 system_call
	set_system_gate(0x80,&system_call);
}

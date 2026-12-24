/*
 *  linux/kernel/fork.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 *  'fork.c' contains the help-routines for the 'fork' system call
 * (see also system_call.s), and some misc functions ('verify_area').
 * Fork is rather simple, once you get the hang of it, but the memory
 * management can be a bitch. See 'mm/mm.c': 'copy_page_tables()'
 */
#include <errno.h>

#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/segment.h>
#include <asm/system.h>

extern void write_verify(unsigned long address);

long last_pid=0;

/*
 * verify_area(addr, size)
 *
 * 检查用户缓冲区 [addr, addr+size) 能否被内核写入：把这个范围覆盖到的每一页
 * 都做一次“写时验证”，让只读的写时复制(COW)共享页提前拆分出私有可写页。
 * 系统调用往用户空间写数据（read/pipe 等）前会先调它，这样内核随后直接写
 * 用户缓冲区时不会遇到 R/W=0 的页而触发缺页/写保护异常。
 */
void verify_area(void * addr,int size)
{
	unsigned long start;

	start = (unsigned long) addr;
	// size 要加上 addr 在当前页内的偏移：start 随后会被向下对齐到页首，
	// 这一段页内偏移（页首→addr）也会被本次范围覆盖，必须计入总长度。
	// 否则当 addr 不在页首时，可能少算一页（例如 addr=...F00, size=0x200 实际跨两页）
	size += start & 0xfff;			// size 加上 start 在该页的页偏移
	start &= 0xfffff000;			// start 的页基址（向下对齐到页首）
	start += get_base(current->ldt[2]);	// 加上段基址得到线性地址
	// 逐页遍历：size 每轮减一页（4096），start 前进一页，直到 size<=0
	while (size>0) {
		size -= 4096;					// 消耗掉这一页
		// 对本页做写时验证（memory.c 的 write_verify）：
		//   PDE 不存在 → 什么都不做（真正写入时才会缺页，由 do_no_page 分配）
		//   PTE 存在且只读((entry&3)==1) → un_wp_page()：
		//     mem_map 显示只有自己在用则直接置 R/W=1；
		//     被多方共享（fork 后的 COW 页）则分配新页、拷贝内容、改 PTE 指向新页并置可写
		write_verify(start);
		start += 4096;					// 转到下一页
	}
}

/* 设置子进程 LDT 并复制页表 */
int copy_mem(int nr,struct task_struct * p)
{
	unsigned long old_data_base,new_data_base,data_limit;
	unsigned long old_code_base,new_code_base,code_limit;

	code_limit=get_limit(0x0f);		// 拿父进程的代码段限长作为子进程的代码段限长，用 lsl 指令
	data_limit=get_limit(0x17);		// 拿父进程的数据段限长作为子进程的数据段限长，用 lsl 指令
	old_code_base = get_base(current->ldt[1]);	// 拿父进程的代码段基址作为子进程的代码段基址，从 task struct 的 ldt[1] 里取
	old_data_base = get_base(current->ldt[2]);	// 拿父进程的数据段基址作为子进程的数据段基址，从 task struct 的 ldt[2] 里取
	if (old_data_base != old_code_base)
		panic("We don't support separate I&D");	// linux 0.11 不支持分离的代码段和数据段，代码段和数据段必须在同一线性地址空间
	if (data_limit < code_limit)
		panic("Bad data_limit");				// 数据段限长必须大于等于代码段限长，否则 panic
	new_data_base = new_code_base = nr * 0x4000000;	// 新进程的代码段和数据段基址 = 任务号 * 64MB
	p->start_code = new_code_base;
	// 设置子进程 LDT 的代码段和数据段描述符的基址，限长等其他字段仍复用父进程的
	set_base(p->ldt[1],new_code_base);
	set_base(p->ldt[2],new_data_base);
	if (copy_page_tables(old_data_base,new_data_base,data_limit)) {
		free_page_tables(new_data_base,data_limit);
		return -ENOMEM;
	}
	return 0;
}

/*
 *  Ok, this is the main fork-routine. It copies the system process
 * information (task[nr]) and sets up the necessary registers. It
 * also copies the data segment in it's entirety.
 */
int copy_process(int nr,long ebp,long edi,long esi,long gs,long none,
		long ebx,long ecx,long edx,
		long fs,long es,long ds,
		long eip,long cs,long eflags,long esp,long ss)
{
	struct task_struct *p;
	int i;
	struct file *f;

	p = (struct task_struct *) get_free_page();	// 拿一个空闲页来当做内核栈兼 task struct
	if (!p)
		return -EAGAIN;
	task[nr] = p;	// 该 task[] 槽位指向新任务的 task_struct
	*p = *current;	/* NOTE! this doesn't copy the supervisor stack */	// 复制父进程的 task_struct 到新任务的 task_struct
	/* 逐个改写新任务的 task_struct 的各个字段 */
	p->state = TASK_UNINTERRUPTIBLE;	// 先挂起；等页表、GDT 都建好了再改回 RUNNING
	p->pid = last_pid;
	p->father = current->pid;
	p->counter = p->priority;			// 初始时间片
	p->signal = 0;						// 子任务不继承父进程的信号和闹钟
	p->alarm = 0;
	p->leader = 0;		/* process leadership doesn't inherit */ // 不算会话首进程
	/* 计时清零，记录创建时刻 */
	p->utime = p->stime = 0;
	p->cutime = p->cstime = 0;
	p->start_time = jiffies;
	/* 设置 TSS 字段，大部分来自 copy_process 的参数（由栈上传入） */
	p->tss.back_link = 0;
	p->tss.esp0 = PAGE_SIZE + (long) p;	// 该任务的内核栈顶指针，也是这一页的末端
	p->tss.ss0 = 0x10;					// 内核数据段
	p->tss.eip = eip;					// 父进程 int 0x80 之后的那条用户指令地址
	p->tss.eflags = eflags;
	p->tss.eax = 0;						// fork() 返回 0 给子进程
	p->tss.ecx = ecx;
	p->tss.edx = edx;
	p->tss.ebx = ebx;
	p->tss.esp = esp;
	p->tss.ebp = ebp;
	p->tss.esi = esi;
	p->tss.edi = edi;
	p->tss.es = es & 0xffff;			// 32 位仅取低 16 位
	p->tss.cs = cs & 0xffff;
	p->tss.ss = ss & 0xffff;
	p->tss.ds = ds & 0xffff;
	p->tss.fs = fs & 0xffff;
	p->tss.gs = gs & 0xffff;
	p->tss.ldt = _LDT(nr);				// 自己的 LDT 选择子（选择 GDT 中自己的 LDT）
	p->tss.trace_bitmap = 0x80000000;	// 无 I/O 权限位图
	/* 如果父进程刚用过 FPU，则为子进程保存浮点现场 */
	if (last_task_used_math == current)
		__asm__("clts ; fnsave %0"::"m" (p->tss.i387));
	// 设置子进程 LDT 并复制页表
	if (copy_mem(nr,p)) {
		task[nr] = NULL;
		free_page((long) p);
		return -EAGAIN;
	}
	// 遍历从父进程复制的文件指针表，增加打开的文件的引用计数
	for (i=0; i<NR_OPEN;i++)
		if (f=p->filp[i]) 	// 该项被占用（指向某个 file）
			f->f_count++;	// 引用计数 +1	
	/* 
	 * 子进程继承了父进程的 pwd（当前目录）、root（根目录）、executable（可执行文件）这三个 inode 指针，
	 * 因此每有一个指针被共享，就要把对应 inode 的 i_count 加 1
	 */		
	if (current->pwd)
		current->pwd->i_count++;
	if (current->root)
		current->root->i_count++;
	if (current->executable)
		current->executable->i_count++;
	// 在 GDT 里设置好子进程的 TSS 和 LDT 描述符
	// nr<<1 是因为每个任务占用 GDT 的两项，TSS 描述符在前，LDT 描述符在后
	set_tss_desc(gdt+(nr<<1)+FIRST_TSS_ENTRY,&(p->tss));
	set_ldt_desc(gdt+(nr<<1)+FIRST_LDT_ENTRY,&(p->ldt));
	// 让子进程的状态变为可运行
	p->state = TASK_RUNNING;	/* do this last, just in case */
	return last_pid;
}

int find_empty_process(void)
{
	int i;

	// 找到并分配一个唯一的 pid
	repeat:
		if ((++last_pid)<0) last_pid=1; // // 自增，溢出就重置为 1。last_pid 是全局变量，由 copy_process 使用
		for(i=0 ; i<NR_TASKS ; i++)
			// 如果撞上仍在使用的 pid（任务还没退出），就继续往后找
			if (task[i] && task[i]->pid == last_pid) goto repeat; 
	// 找一个空闲的 task[] 槽位
	for(i=1 ; i<NR_TASKS ; i++)	// 从 1 开始，0 号是 init_task（任务 0），不能被占用
		if (!task[i])
			return i; // 返回 task[] 的下标
	return -EAGAIN; // 没有空闲的 task[] 槽位就报错
}

/*
 *  linux/kernel/exit.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <errno.h>
#include <signal.h>
#include <sys/wait.h>

#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/tty.h>
#include <asm/segment.h>

int sys_pause(void);
int sys_close(int fd);

void release(struct task_struct * p)
{
	int i;

	if (!p)
		return;
	for (i=1 ; i<NR_TASKS ; i++)
		if (task[i]==p) {
			task[i]=NULL;
			free_page((long)p);
			schedule();
			return;
		}
	panic("trying to release non-existent task");
}

static inline int send_sig(long sig,struct task_struct * p,int priv)
{
	if (!p || sig<1 || sig>32)
		return -EINVAL;
	if (priv || (current->euid==p->euid) || suser())
		p->signal |= (1<<(sig-1));
	else
		return -EPERM;
	return 0;
}

static void kill_session(void)
{
	struct task_struct **p = NR_TASKS + task;
	
	while (--p > &FIRST_TASK) {
		if (*p && (*p)->session == current->session)
			(*p)->signal |= 1<<(SIGHUP-1);
	}
}

/*
 * XXX need to check permissions needed to send signals to process
 * groups, etc. etc.  kill() permissions semantics are tricky!
 */
int sys_kill(int pid,int sig)
{
	struct task_struct **p = NR_TASKS + task;
	int err, retval = 0;

	if (!pid) while (--p > &FIRST_TASK) {
		if (*p && (*p)->pgrp == current->pid) 
			if (err=send_sig(sig,*p,1))
				retval = err;
	} else if (pid>0) while (--p > &FIRST_TASK) {
		if (*p && (*p)->pid == pid) 
			if (err=send_sig(sig,*p,0))
				retval = err;
	} else if (pid == -1) while (--p > &FIRST_TASK)
		if (err = send_sig(sig,*p,0))
			retval = err;
	else while (--p > &FIRST_TASK)
		if (*p && (*p)->pgrp == -pid)
			if (err = send_sig(sig,*p,0))
				retval = err;
	return retval;
}

/*
 * tell_father(pid)
 *
 * 通知 pid 这个父进程：它的一个子进程已经退出（do_exit 调用）。
 * 具体做法是在父进程的 signal 位图上置位 SIGCHLD，
 * 这样父进程从 sleep_on/interruptible_sleep_on(waitpid 里) 醒来后就能
 * 去回收僵尸子进程。
 * 如果找不到这个父进程（或 pid 为 0），说明没有父进程可通知，就直接调用
 * release(current) 把自己释放掉（0.11 里这是一个兜底的不太好的做法）。
 */
static void tell_father(int pid)
{
	int i;

	if (pid)			// pid==0 说明没有父亲，直接跳到下面兜底释放
		for (i=0;i<NR_TASKS;i++) {
			if (!task[i])					// 空槽位
				continue;
			if (task[i]->pid != pid)		// 不是要找的那个父进程
				continue;
			// 找到了：在它的 signal 位图上置 SIGCHLD，然后返回
			task[i]->signal |= (1<<(SIGCHLD-1));
			return;
		}
/* if we don't find any fathers, we just release ourselves */
/* This is not really OK. Must change it to make father 1 */
	// 没找到父进程：打印告警并把自己释放掉（free_page + schedule）
	printk("BAD BAD - no father found\n\r");
	release(current);
}

/*
 * do_exit(code)
 *
 * 进程退出的真正实现（sys_exit、以及信号杀死进程等都会走到这里）。
 * 步骤：释放自己的地址空间(页表) → 把孤儿（子进程）托付给 init → 关闭所有打开
 * 的文件 → 释放 pwd/root/executable 的引用 → 处理会话/控制终端 →
 * 把自己置为僵尸(TASK_ZOMBIE)并记下 exit_code → 通知父进程 → schedule()
 * 让出 CPU。调用者永远不会返回（最后一个 return 只是用来消除编译器警告）。
 *
 * code 的含义与 wait 的状态码一致：正常退出是“退出码<<8”，被信号杀死则是信号号。
 */
int do_exit(long code)
{
	int i;

	// 1. 释放本进程的地址空间：用户代码段(0x0f)与数据段(0x17)的页表及数据页
	//    （基址由 LDT 的 base 得到，长度由 LDT 的 limit 得到）
	free_page_tables(get_base(current->ldt[1]),get_limit(0x0f));
	free_page_tables(get_base(current->ldt[2]),get_limit(0x17));
	// 2. 处理自己的子进程：它们成了孤儿，改认 init(pid 1) 做父亲；
	//    若其中有已经是僵尸的，要给 init 发 SIGCHLD（让 init 去收割）
	for (i=0 ; i<NR_TASKS ; i++)
		if (task[i] && task[i]->father == current->pid) {
			task[i]->father = 1;
			if (task[i]->state == TASK_ZOMBIE)
				/* assumption task[1] is always init */
				(void) send_sig(SIGCHLD, task[1], 1);
		}
	// 3. 关闭本进程打开的所有文件描述符（对 file/inode 引用计数 -1）
	for (i=0 ; i<NR_OPEN ; i++)
		if (current->filp[i])
			sys_close(i);
	// 4. 释放 当前目录/根目录/可执行文件 三个 inode 的引用
	iput(current->pwd);
	current->pwd=NULL;
	iput(current->root);
	current->root=NULL;
	iput(current->executable);
	current->executable=NULL;
	// 5. 若是会话首进程也有控制终端：把该 tty 的前台进程组清掉
	if (current->leader && current->tty >= 0)
		tty_table[current->tty].pgrp = 0;
	// 6. 若本进程刚用过数学协处理器，清掉“最后使用者”标记
	if (last_task_used_math == current)
		last_task_used_math = NULL;
	// 7. 若是会话首进程（leader）：给同会话的所有进程发 SIGHUP（终端挂断）
	if (current->leader)
		kill_session();
	// 8. 进入僵尸态：进程不再运行，只留 task_struct 给父进程 wait 取退出码；
	//    记下退出码（状态码格式由调用者按约定传入）
	current->state = TASK_ZOMBIE;
	current->exit_code = code;
	// 9. 通知父进程（置其 SIGCHLD 信号；若找不到父亲就直接释放自己）
	tell_father(current->father);
	// 10. 让出 CPU，调度别的进程；此后本进程再也不会被调度（state=ZOMBIE）
	schedule();
	return (-1);	/* just to suppress warnings */
}

int sys_exit(int error_code)
{
	return do_exit((error_code&0xff)<<8);
}

/*
 * sys_waitpid(pid, stat_addr, options)
 *
 * waitpid 系统调用：等待一个子进程状态改变（退出/被信号杀死/停止），
 * 回收僵尸子进程并把它的退出码写到用户地址 stat_addr。
 *
 *   pid 的取值决定等哪个子进程：
 *     pid > 0 : 等 pid 这个特定的子进程
 *     pid == 0: 等与当前进程同一个进程组(pgrp)的任何子进程
 *     pid == -1: 等任何子进程（上面两个条件都不加）
 *     pid < -1 : 等进程组号等于 -pid 的任何子进程
 *   options:
 *     WNOHANG  —— 不阻塞：有符合条件的子进程但都还没退出时，立即返回 0
 *     WUNTRACED—— 报告 TASK_STOPPED 的子进程
 *   stat_addr: 用户态指针，退出码写进去（put_fs_long）
 *   返回值：被回收子进程的 pid；出错返回负错误码（-ECHILD 没有子进程、
 *           -EINTR 等待时被信号打断）。
 */
int sys_waitpid(pid_t pid,unsigned long * stat_addr, int options)
{
	int flag, code;
	struct task_struct ** p;

	// 先确保用户缓冲区可写（4 字节），必要时做写时复制拆分
	verify_area(stat_addr,4);
repeat:
	flag=0;				// 是否找到“符合条件但还没退出”的子进程（用于决定要不要睡）
	// 从 task[63] 倒着扫到 task[1]（不含 task[0]）
	for(p = &LAST_TASK ; p > &FIRST_TASK ; --p) {
		if (!*p || *p == current)			// 空槽位 / 自己，跳过
			continue;
		if ((*p)->father != current->pid)	// 不是我的子进程，跳过
			continue;
		// 按 pid 参数过滤
		if (pid>0) {
			if ((*p)->pid != pid)			// 只认指定 pid
				continue;
		} else if (!pid) {
			if ((*p)->pgrp != current->pgrp)	// pid==0：同进程组
				continue;
		} else if (pid != -1) {
			if ((*p)->pgrp != -pid)		// pid<-1：指定进程组
				continue;
		}
		// pid == -1 时不过滤，等任何子进程
		switch ((*p)->state) {
			case TASK_STOPPED:				// 子进程被停止
				if (!(options & WUNTRACED))	// 没要求报告停止，不算
					continue;
				put_fs_long(0x7f,stat_addr);	// 状态码 0x7f 表示“已停止”
				return (*p)->pid;
			case TASK_ZOMBIE:				// 僵尸（已退出未回收）
				// 把子进程的累计用户/系统时间加到父进程的 cutime/cstime
				current->cutime += (*p)->utime;
				current->cstime += (*p)->stime;
				flag = (*p)->pid;			// 记录要返回的 pid
				code = (*p)->exit_code;		// 子进程退出码
				release(*p);				// 回收：清 task[]、free_page、schedule
				put_fs_long(code,stat_addr);	// 退出码写回用户空间
				return flag;
			default:						// 其他状态（还活着/运行/睡眠）
				flag=1;					// 记下“有符合条件但未退出的子进程”
				continue;
		}
	}
	if (flag) {				// 有符合条件的子进程但都没退出 → 需要等
		if (options & WNOHANG)	// WNOHANG：不阻塞，直接返回 0
			return 0;
		current->state=TASK_INTERRUPTIBLE;	// 可中断睡眠
		schedule();							// 让出 CPU，等子进程退出时 SIGCHLD 唤醒
		// 醒来后：若 SIGCHLD 已被清除（就是被它叫醒的）→ 回去重新扫描
		// 否则说明是被别的信号唤醒的 → 返回 -EINTR
		if (!(current->signal &= ~(1<<(SIGCHLD-1))))
			goto repeat;
		else
			return -EINTR;
	}
	// 完全找不到符合条件的子进程
	return -ECHILD;
}



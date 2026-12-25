/*
 *  linux/init/main.c
 *
 *  (C) 1991  Linus Torvalds
 */

#define __LIBRARY__
#include <unistd.h>
#include <time.h>

/*
 * we need this inline - forking from kernel space will result
 * in NO COPY ON WRITE (!!!), until an execve is executed. This
 * is no problem, but for the stack. This is handled by not letting
 * main() use the stack at all after fork(). Thus, no function
 * calls - which means inline code for fork too, as otherwise we
 * would use the stack upon exit from 'fork()'.
 *
 * Actually only pause and fork are needed inline, so that there
 * won't be any messing with the stack from main(), but we define
 * some others too.
 */

// 定义了 fork、pause、setup、sync 四个系统调用函数，仅供初始化阶段使用
static inline _syscall0(int,fork)
static inline _syscall0(int,pause)
// 读硬盘几何参数 → 确认硬盘数量 → 读分区表 → 挂载根文件系统（可选先装 ramdisk）。
static inline _syscall1(int,setup,void *,BIOS)
static inline _syscall0(int,sync)

#include <linux/tty.h>
#include <linux/sched.h>
#include <linux/head.h>
#include <asm/system.h>
#include <asm/io.h>

#include <stddef.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>

#include <linux/fs.h>

static char printbuf[1024];

extern int vsprintf();
extern void init(void);
extern void blk_dev_init(void);
extern void chr_dev_init(void);
extern void hd_init(void);
extern void floppy_init(void);
extern void mem_init(long start, long end);
extern long rd_init(long mem_start, int length);
extern long kernel_mktime(struct tm * tm);
extern long startup_time;

/*
 * This is set up by the setup-routine at boot-time
 */
#define EXT_MEM_K (*(unsigned short *)0x90002)		// 扩展内存大小，单位为 KB
#define DRIVE_INFO (*(struct drive_info *)0x90080)	// 硬盘驱动器参数表
#define ORIG_ROOT_DEV (*(unsigned short *)0x901FC)	// 根设备号

/*
 * Yeah, yeah, it's ugly, but I cannot find how to do this correctly
 * and this seems to work. I anybody has more info on the real-time
 * clock I'd be interested. Most of this was trial and error, and some
 * bios-listing reading. Urghh.
 */

#define CMOS_READ(addr) ({ \
outb_p(0x80|addr,0x70); \
inb_p(0x71); \
})

#define BCD_TO_BIN(val) ((val)=((val)&15) + ((val)>>4)*10)

/* 从 CMOS 实时时钟读开机时刻，算出 Unix 时间戳存入 startup_time */
static void time_init(void)
{
	struct tm time;

	do {
		time.tm_sec = CMOS_READ(0);
		time.tm_min = CMOS_READ(2);
		time.tm_hour = CMOS_READ(4);
		time.tm_mday = CMOS_READ(7);
		time.tm_mon = CMOS_READ(8);
		time.tm_year = CMOS_READ(9);
	} while (time.tm_sec != CMOS_READ(0));
	// CMOS 默认输出 BCD 码（如 0x59 表示 59），要转成普通整数
	BCD_TO_BIN(time.tm_sec);
	BCD_TO_BIN(time.tm_min);
	BCD_TO_BIN(time.tm_hour);
	BCD_TO_BIN(time.tm_mday);
	BCD_TO_BIN(time.tm_mon);
	BCD_TO_BIN(time.tm_year);
	// CMOS 的月份是 1~12，而 struct tm 约定 0~11，所以减一
	time.tm_mon--;
	// 转成时间戳
	// kernel_mktime()（mktime.c）把年月日时分秒折算成自 1970-01-01 00:00:00 起的秒数
	startup_time = kernel_mktime(&time);
}

static long memory_end = 0;
static long buffer_memory_end = 0;
static long main_memory_start = 0;

struct drive_info { char dummy[32]; } drive_info;

void main(void)		/* This really IS void, no error here. */
{			/* The startup routine assumes (well, ...) this */
/*
 * Interrupts are still disabled. Do necessary setups, then
 * enable them
 */
	/*
	 * 读取（备份）机器系统数据区域的原始根设备号，驱动器信息，内存大小信息到 C 的全局变量中
	 * 这些机器系统数据是由 setup.s 在内核启动时从 BIOS 中读取的，存储在 0x90000 处的机器系统数据区域中
	 */
 	ROOT_DEV = ORIG_ROOT_DEV;
 	drive_info = DRIVE_INFO;
	memory_end = (1<<20) + (EXT_MEM_K<<10);	// 1MB + 扩展内存大小
	memory_end &= 0xfffff000;				// 4KB 对齐
	// 16MB 以上的内存不使用
	if (memory_end > 16*1024*1024)
		memory_end = 16*1024*1024;
	/*
	 * 根据机器内存大小设置缓冲区末端地址：
	 * 1MB < 内存 <= 6MB，缓冲区末端地址 = 1MB
	 * 6MB < 内存 <= 12MB，缓冲区末端地址 = 2MB
	 * 12MB < 内存 <= 16MB，缓冲区末端地址 = 4MB
	 */ 
	if (memory_end > 12*1024*1024) 
		buffer_memory_end = 4*1024*1024;
	else if (memory_end > 6*1024*1024)
		buffer_memory_end = 2*1024*1024;
	else
		buffer_memory_end = 1*1024*1024;
	// 主内存起始地址为缓冲区末端地址
	main_memory_start = buffer_memory_end;
#ifdef RAMDISK
	// 默认主内存紧接缓冲区之后。
	// 如果编译时定义了 RAMDISK，就在缓冲区后面划一块当虚拟盘，rd_init 返回占用字节数后，主内存再后移。
	main_memory_start += rd_init(main_memory_start, RAMDISK*1024);
#endif
	// 初始化内存管理，设置内存页映射表 mem_map[]，标记内核+缓冲区占用的内存页为 USED，主内存空闲的内存页为 0
	mem_init(main_memory_start,memory_end);
	// 初始化 IDT：设置异常处理程序入口地址，设置中断门/陷阱门属性
	trap_init();
	// 初始化块设备请求队列
	blk_dev_init();
	// 初始化字符设备，实际为空
	chr_dev_init();
	// 初始化 tty 设备
	tty_init();
	// 初始化系统时间，得到自 1970-01-01 00:00:00 起的秒数
	time_init();
	// 初始化调度器：设置任务 0 的 TSS/LDT 描述符，清空其余任务的 TSS/LDT，设置 TR/LDTR，
	// 设置定时器 100Hz 并注册时钟中断处理程序，设置系统调用入口
	sched_init();
	// 初始化缓冲池，建立 Linux 0.11 的块设备缓冲区管理结构（buffer cache 的元数据 + 数据块），
	// 并把空闲链表和哈希表初始化好
	buffer_init(buffer_memory_end);
	// 初始化硬盘
	hd_init();
	// 初始化软盘
	floppy_init();
	// 此处才开中断，之前都处于关中断状态
	sti();
	move_to_user_mode();
	if (!fork()) {		/* we count on this going ok */	// 子进程返回值为 0，父进程返回值为子进程 pid
		init();	// 只有子进程才会执行 init()
	}
/*
 *   NOTE!!   For any other task 'pause()' would mean we have to get a
 * signal to awaken, but task0 is the sole exception (see 'schedule()')
 * as task 0 gets activated at every idle moment (when no other tasks
 * can run). For task0 'pause()' just means we go check if some other
 * task can run, and if not we return here.
 */
	for(;;) pause();
}

static int printf(const char *fmt, ...)
{
	va_list args;
	int i;

	va_start(args, fmt);
	write(1,printbuf,i=vsprintf(printbuf, fmt, args));
	va_end(args);
	return i;
}

static char * argv_rc[] = { "/bin/sh", NULL };
static char * envp_rc[] = { "HOME=/", NULL };

static char * argv[] = { "-/bin/sh",NULL };
static char * envp[] = { "HOME=/usr/root", NULL };

/*
 * init()
 *
 * 进程 1（由 main() 里 fork 出来的那个子进程）执行的函数，是第一个真正的
 * 用户态“进程 1”；它是所有其他用户进程的祖先进程（pid 1），永远不会退出。
 *
 * 做四件事：
 *   1. setup(&drive_info)：sys_setup 系统调用，初始化硬盘/分区/根文件系统挂载
 *      （main() 里并没有调用它，这是唯一一次真正调用）
 *   2. 打开 /dev/tty0 并 dup 两次 → 让 fd 0/1/2 指向控制台终端，这样后面的
 *      printf 才有输出，fork 出的子进程（shell）也继承这三个 fd
 *   3. 打印缓冲区数量/空闲内存信息
 *   4. 从 /etc/rc 启动 shell（RC 方式），等它结束后进入无限循环：不断 fork 出
 *      shell 并 wait 它结束，若 shell 退出就打印退出码、sync、再起一个
 */
void init(void)
{
	int pid,i;

	// 系统调用：初始化硬盘分区表、挂载根文件系统（sys_setup 只允许调用一次）
	// 参数 &drive_info 是 setup.s 从 BIOS 备份来的硬盘参数
	setup((void *) &drive_info);
	// 打开控制台终端；此时进程 1 没有任何打开的 fd，所以最小空闲 fd 是 0，
	// open 返回 0，即 fd 0 指向 /dev/tty0（O_RDWR 读写）
	(void) open("/dev/tty0",O_RDWR,0);
	// 两次 dup(0)：把 fd 1（stdout）和 fd 2（stderr）也指向同一个 tty0
	(void) dup(0);
	(void) dup(0);
	// 打印启动信息：缓冲区块数及其总字节数、剩余空闲内存
	printf("%d buffers = %d bytes buffer space\n\r",NR_BUFFERS,
		NR_BUFFERS*BLOCK_SIZE);
	printf("Free mem: %d bytes\n\r",memory_end-main_memory_start);
	// fork 一个子进程来跑 /etc/rc 里的初始化脚本（用 /bin/sh 解释它）
	if (!(pid=fork())) {
		// 子进程：把 fd 0 关掉，再以只读方式打开 /etc/rc，
		// 这样最小空闲 fd 0 就被 /etc/rc 占用 → shell 的 stdin 变成 rc 脚本
		close(0);
		if (open("/etc/rc",O_RDONLY,0))
			_exit(1);			// 脚本不存在/打不开 → 退出码 1
		// 用这个 shell 执行 rc 脚本（shell 默认从 stdin 里读命令来执行）
		execve("/bin/sh",argv_rc,envp_rc);
		_exit(2);				// execve 失败 → 退出码 2
	}
	// 父进程（进程 1）等这个子进程结束：wait(&i) 返回结束的子进程 pid，
	// 不等于 pid 就继续等（处理被其他信号/子进程打断的情况）
	if (pid>0)
		while (pid != wait(&i))
			/* nothing */;
	// rc 脚本跑完之后进入无限循环：每次 fork 一个新 shell 并等待它结束
	while (1) {
		if ((pid=fork())<0) {
			printf("Fork failed in init\r\n");	// fork 失败（任务表满）
			continue;
		}
		if (!pid) {
			// 子进程：关闭继承来的 0/1/2，成为新的会话首进程（脱离原控制终端）
			close(0);close(1);close(2);
			setsid();				// 新建会话，成为会话首进程
			// 重新打开 /dev/tty0 作为 0/1/2（新会话的控制终端）
			(void) open("/dev/tty0",O_RDWR,0);
			(void) dup(0);
			(void) dup(0);
			// 执行登录 shell："-/bin/sh" 前面的 '-' 表示是登录 shell（会读 /etc/profile 之类）
			_exit(execve("/bin/sh",argv,envp));
		}
		// 父进程：等这个 shell 结束（wait 返回任意子进程，直到是 pid 为止）
		while (1)
			if (pid == wait(&i))
				break;
		printf("\n\rchild %d died with code %04x\n\r",pid,i);
		sync();					// 把缓冲区里的数据同步回磁盘
		// 然后回到 while(1) 顶部再 fork 一个新的 shell（相当于“重新登录”）
	}
	_exit(0);	/* NOTE! _exit, not exit() */
}

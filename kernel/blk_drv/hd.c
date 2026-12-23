/*
 *  linux/kernel/hd.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * This is the low-level hd interrupt support. It traverses the
 * request-list, using interrupts to jump between functions. As
 * all the functions are called within interrupts, we may not
 * sleep. Special care is recommended.
 * 
 *  modified by Drew Eckhardt to check nr of hd's from the CMOS.
 */

#include <linux/config.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/hdreg.h>
#include <asm/system.h>
#include <asm/io.h>
#include <asm/segment.h>

#define MAJOR_NR 3
#include "blk.h"

#define CMOS_READ(addr) ({ \
outb_p(0x80|addr,0x70); \
inb_p(0x71); \
})

/* Max read/write errors/sector */
#define MAX_ERRORS	7
#define MAX_HD		2

static void recal_intr(void);

static int recalibrate = 1;
static int reset = 1;

/*
 *  This struct defines the HD's and their types.
 *
 *  硬盘几何参数（CHS 模型），用于老式 IDE/ST-506 硬盘：
 *    head  : 磁头数（1~16）。计算总扇区 head*sect*cyl，发命令时用 head-1 编码
 *    sect  : 每磁道扇区数（常见 17、63）。计算总扇区数，并写进驱动器参数
 *    cyl   : 柱面数（常见 615 等）。计算总扇区数；hd_info[1].cyl 非零则 NR_HD=2
 *    wpcom : 写预补偿柱面号（write precompensation）。wpcom>>2 写入控制器
 *    lzone : 着陆区柱面号（landing zone）。正常使用中未用到，供磁头停靠参考
 *    ctl   : 控制字节。磁头数<=8 时为 0，>8 时为 8（8-bit / 16-bit 控制模式）
 */
struct hd_i_struct {
	int head,sect,cyl,wpcom,lzone,ctl;
	};
#ifdef HD_TYPE
struct hd_i_struct hd_info[] = { HD_TYPE };
#define NR_HD ((sizeof (hd_info))/(sizeof (struct hd_i_struct)))
#else
struct hd_i_struct hd_info[] = { {0,0,0,0,0,0},{0,0,0,0,0,0} };
static int NR_HD = 0;
#endif

/*
 * hd[] 数组按每块硬盘 5 项组织：
 *
 * 下标		设备号		 含义
 * i*5	  0x300+i*5	   整盘
 * i*5+1  第 1 分区	 后面从 MBR 读入
 * i*5+2  第 2 分区	
 * i*5+3  第 3 分区	
 * i*5+4  第 4 分区	
 */
static struct hd_struct {
	long start_sect;
	long nr_sects;
} hd[5*MAX_HD]={{0,0},};

#define port_read(port,buf,nr) \
__asm__("cld;rep;insw"::"d" (port),"D" (buf),"c" (nr):"cx","di")

#define port_write(port,buf,nr) \
__asm__("cld;rep;outsw"::"d" (port),"S" (buf),"c" (nr):"cx","si")

extern void hd_interrupt(void);
extern void rd_load(void);

/* This may be used only once, enforced by 'static int callable' */
/* 
 * 读硬盘几何参数 → 确认硬盘数量 → 读分区表 → 挂载根文件系统（可选先装 ramdisk）
 */
int sys_setup(void * BIOS)
{
	static int callable = 1;	// 防重复调用：该函数被设计为只使用一次
	int i,drive;
	unsigned char cmos_disks;
	struct partition *p;
	struct buffer_head * bh;

	if (!callable)
		return -1;
	callable = 0;
// HD_TYPE 是一个可选编译期宏（定义在 config.h:29），用来手工固定硬盘的几何参数
// 它是 BIOS 拿不到参数时的兜底手段，正常情况不定义，由下面代码从 drive_info 里读出
#ifndef HD_TYPE
	for (drive=0 ; drive<2 ; drive++) {
		hd_info[drive].cyl = *(unsigned short *) BIOS;
		hd_info[drive].head = *(unsigned char *) (2+BIOS);
		hd_info[drive].wpcom = *(unsigned short *) (5+BIOS);
		hd_info[drive].ctl = *(unsigned char *) (8+BIOS);
		hd_info[drive].lzone = *(unsigned short *) (12+BIOS);
		hd_info[drive].sect = *(unsigned char *) (14+BIOS);
		BIOS += 16;
	}
	if (hd_info[1].cyl)
		NR_HD=2;
	else
		NR_HD=1;
#endif
	// 计算每块硬盘的总扇区数，并初始化 hd[] 分区表的第一项（每块硬盘的整个空间）
	for (i=0 ; i<NR_HD ; i++) {
		hd[i*5].start_sect = 0;						// 从扇区 0 开始
		hd[i*5].nr_sects = hd_info[i].head*			// 总扇区数：磁头数 ×每磁道扇区数 × 柱面数
				hd_info[i].sect*hd_info[i].cyl;
	}

	/*
		We querry CMOS about hard disks : it could be that 
		we have a SCSI/ESDI/etc controller that is BIOS
		compatable with ST-506, and thus showing up in our
		BIOS table, but not register compatable, and therefore
		not present in CMOS.

		Furthurmore, we will assume that our ST-506 drives
		<if any> are the primary drives in the system, and 
		the ones reflected as drive 1 or 2.

		The first drive is stored in the high nibble of CMOS
		byte 0x12, the second in the low nibble.  This will be
		either a 4 bit drive type or 0xf indicating use byte 0x19 
		for an 8 bit type, drive 1, 0x1a for drive 2 in CMOS.

		Needless to say, a non-zero value means we have 
		an AT controller hard disk for that drive.

		
	*/
	// 通过 CMOS 的 0x12 字节确认是否真有硬盘，并修正 NR_HD
	// CMOS 0x12 的高 4 位和低 4 位分别表示两块盘的类型；值为非 0 表示存在一块 AT 控制器硬盘。
	// 如果该字节为 0，就说明只有 BIOS 表中有记录、但硬盘实际并不存在，于是把 NR_HD 置 0。
	if ((cmos_disks = CMOS_READ(0x12)) & 0xf0)	// 高四位非 0
		if (cmos_disks & 0x0f)					// 低四位也非 0
			NR_HD = 2;
		else
			NR_HD = 1;
	else										// 高四位为 0
		NR_HD = 0;
	// 根据实际的硬盘数修正前面的计算
	for (i = NR_HD ; i < 2 ; i++) {
		hd[i*5].start_sect = 0;
		hd[i*5].nr_sects = 0;
	}
	
	/*
	 * 设备号（dev_t）：
	 *   内核用一个 16 位整数标识设备，拆成两段：
	 *     MAJOR(a) = a >> 8    主设备号：决定用哪个驱动（这里 3 = 硬盘驱动）
	 *     MINOR(a) = a & 0xff  次设备号：决定该驱动下的哪个设备/分区
	 *   硬盘的次设备号按"每块盘占 5 个"编号：
	 *     0 整盘 0、1~4 第 1 块盘的 4 个分区、5 整盘 1、6~9 第 2 块盘的 4 个分区...
	 *   所以 0x300 + drive*5 = 主设备号 3，次设备号 drive*5，即第 drive 块整盘。
	 *   block 参数 0 表示读该盘第 0 块（前 1024 字节，含第 0 扇区的 MBR）。
	 */

	// 对每块硬盘，读取硬盘的分区表
	for (drive=0 ; drive<NR_HD ; drive++) {
		if (!(bh = bread(0x300 + drive*5,0))) {
			printk("Unable to read partition table of drive %d\n\r",
				drive);
			panic("");
		}
		if (bh->b_data[510] != 0x55 || (unsigned char)
		    bh->b_data[511] != 0xAA) {
			printk("Bad partition table on drive %d\n\r",drive);
			panic("");
		}
		p = 0x1BE + (void *)bh->b_data;
		for (i=1;i<5;i++,p++) {
			hd[i+5*drive].start_sect = p->start_sect;
			hd[i+5*drive].nr_sects = p->nr_sects;
		}
		brelse(bh);
	}
	if (NR_HD)
		printk("Partition table%s ok.\n\r",(NR_HD>1)?"s":"");
	rd_load();
	mount_root();
	return (0);
}

static int controller_ready(void)
{
	int retries=10000;

	while (--retries && (inb_p(HD_STATUS)&0xc0)!=0x40);
	return (retries);
}

static int win_result(void)
{
	int i=inb_p(HD_STATUS);

	if ((i & (BUSY_STAT | READY_STAT | WRERR_STAT | SEEK_STAT | ERR_STAT))
		== (READY_STAT | SEEK_STAT))
		return(0); /* ok */
	if (i&1) i=inb(HD_ERROR);
	return (1);
}

/*
 * hd_out()
 *
 * 向 IDE 控制器写一条任务文件寄存器（task file）命令：
 *   drive    物理盘号（0/1），head 磁头号（0~15）
 *   nsect    要传输的扇区数、sect 起始扇区（1 基）、cyl 起始柱面
 *   cmd      命令字（WIN_READ / WIN_WRITE / WIN_SPECIFY / WIN_RESTORE ...）
 *   intr_addr 命令完成后由硬盘中断进入的处理函数（记到 do_hd，
 *            硬盘中断 hd_interrupt 会 xchgl 取出它并 call 之）
 *
 * 端口按 HD_DATA(0x1f0) 起依次占 8 个：
 *   0x1f0 HD_DATA     数据（这里没写）
 *   0x1f1 HD_PRECOMP  写预补偿柱面号（wpcom>>2）
 *   0x1f2 HD_NSECTOR  扇区数
 *   0x1f3 HD_SECTOR   起始扇区号
 *   0x1f4 HD_LCYL     柱面号低 8 位
 *   0x1f5 HD_HCYL     柱面号高 8 位
 *   0x1f6 HD_CURRENT  0xA0 | (drive<<4) | head（101dhhhh）
 *   0x1f7 HD_COMMAND  命令字，写入即触发控制器执行
 * 另：0x3f6(HD_CMD) 先写 ctl 控制位。
 *
 * 关于扇区数与中断：nsect 写进 0x1f2，是一次命令要传输的扇区总数（0.11 里
 * 一个块 = 2 扇区），但硬盘控制器每完成一个扇区的传输就发一次 IRQ14。
 * 所以真正的数据搬运和中断是“逐扇区”推进的：hd_out 只负责一次性设好总数，
 * 每个扇区由 read_intr / write_intr 每次搬 512B 并 --nr_sectors，直到归零。
 */
static void hd_out(unsigned int drive,unsigned int nsect,unsigned int sect,
		unsigned int head,unsigned int cyl,unsigned int cmd,
		void (*intr_addr)(void))
{
	register int port asm("dx");

	if (drive>1 || head>15)
		panic("Trying to write bad sector");
	if (!controller_ready())			// 等控制器就绪（BUSY=0, READY=1）
		panic("HD controller not ready");
	do_hd = intr_addr;					// 记录本次命令完成后要调用的中断处理函数
	outb_p(hd_info[drive].ctl,HD_CMD);	// 控制寄存器（中断使能等）
	port=HD_DATA;
	outb_p(hd_info[drive].wpcom>>2,++port);	// 0x1f1 写预补偿
	outb_p(nsect,++port);				// 0x1f2 扇区数
	outb_p(sect,++port);				// 0x1f3 起始扇区
	outb_p(cyl,++port);					// 0x1f4 柱面低 8 位
	outb_p(cyl>>8,++port);				// 0x1f5 柱面高 8 位
	outb_p(0xA0|(drive<<4)|head,++port);	// 0x1f6 驱动器/磁头
	// hd_out 最后写入 0x1F7（HD_COMMAND）是触发点：控制器收到命令字后会把状态寄存器置 BUSY，随后开始执行命令
	// 命令写入后控制器立即开始动作，CPU 不用等，直接返回；结果由中断通知
	outb(cmd,++port);					// 0x1f7 命令字，触发执行
}

static int drive_busy(void)
{
	unsigned int i;

	for (i = 0; i < 10000; i++)
		if (READY_STAT == (inb_p(HD_STATUS) & (BUSY_STAT|READY_STAT)))
			break;
	i = inb(HD_STATUS);
	i &= BUSY_STAT | READY_STAT | SEEK_STAT;
	if (i == READY_STAT | SEEK_STAT)
		return(0);
	printk("HD controller times out\n\r");
	return(1);
}

/*
 * reset_controller()
 *
 * 给 IDE 控制器发复位脉冲并等它恢复正常：
 *   HD_CMD(0x3f6) 是控制端口（Device Control Register），bit2 = SRST（软件复位）。
 *   1. outb(4, HD_CMD)         置 SRST=1，开始复位
 *   2. 空循环 100 次 nop       CPU 稍作等待（让复位信号保持一小会儿）
 *   3. outb(ctl & 0x0f, HD_CMD) 清 SRST（并恢复中断使能位等低 4 位），结束复位
 *   4. drive_busy()             轮询状态寄存器，等控制器不再 BUSY；超时则打印告警
 *   5. inb(HD_ERROR) != 1       复位后错误寄存器应为 1（表示"无错误"），否则打印失败码
 * 本函数只打印告警、不返回失败值，调用方照常继续。
 */
static void reset_controller(void)
{
	int	i;

	outb(4,HD_CMD);						// SRST=1：开始软件复位
	for(i = 0; i < 100; i++) nop();		// 等待复位脉冲保持一会儿
	outb(hd_info[0].ctl & 0x0f ,HD_CMD);	// SRST=0：结束复位，恢复控制位
	if (drive_busy())					// 等控制器退出 BUSY 状态
		printk("HD-controller still busy\n\r");
	if ((i = inb(HD_ERROR)) != 1)		// 复位后错误寄存器应为 1 表示正常
		printk("HD-controller reset failed: %02x\n\r",i);
}

static void reset_hd(int nr)
{
	reset_controller();
	hd_out(nr,hd_info[nr].sect,hd_info[nr].sect,hd_info[nr].head-1,
		hd_info[nr].cyl,WIN_SPECIFY,&recal_intr);
}

void unexpected_hd_interrupt(void)
{
	printk("Unexpected HD interrupt\n\r");
}

static void bad_rw_intr(void)
{
	if (++CURRENT->errors >= MAX_ERRORS)
		end_request(0);
	if (CURRENT->errors > MAX_ERRORS/2)
		reset = 1;
}

/*
 * read_intr()
 *
 * 硬盘中断处理函数中的“读”续体：每完成一个扇区的传输就被
 * _hd_interrupt 通过 do_hd 调用一次（do_hd_request 发 WIN_READ 时
 * 把 do_hd 设成本函数）。
 */
static void read_intr(void)
{
	// 先检查控制器状态，出错就计入错误次数并重试当前请求
	if (win_result()) {
		bad_rw_intr();
		do_hd_request();
		return;
	}
	// 从数据端口读出一个扇区（256 字 = 512B）到当前缓冲区位置
	port_read(HD_DATA,CURRENT->buffer,256);
	CURRENT->errors = 0;		// 本次传输成功，错误计数清零
	CURRENT->buffer += 512;		// 缓冲区指针后移一个扇区
	CURRENT->sector++;			// 扇区号加一
	// 还有扇区要读：把 do_hd 保持为 read_intr，等下一个扇区的中断再进来
	if (--CURRENT->nr_sectors) {
		do_hd = &read_intr;
		return;
	}
	// 全部扇区读完：结束本请求（解锁 buffer、前移 CURRENT），并处理下一个请求
	end_request(1);
	do_hd_request();
}

/*
 * write_intr()
 *
 * 硬盘中断处理函数中的“写”续体：每写完一个扇区后由中断进入。
 * do_hd_request 发 WIN_WRITE 时把 do_hd 设成本函数；第一个扇区
 * 是 do_hd_request 里忙等 DRQ 后直接写完的，这里处理后续扇区。
 */
static void write_intr(void)
{
	if (win_result()) {
		bad_rw_intr();
		do_hd_request();
		return;
	}
	// 还有扇区要写：扇区号、缓冲区各进一格，再写一个扇区（256 字 = 512B）
	if (--CURRENT->nr_sectors) {
		CURRENT->sector++;
		CURRENT->buffer += 512;
		do_hd = &write_intr;
		port_write(HD_DATA,CURRENT->buffer,256);
		return;
	}
	// 全部写完：结束本请求并处理下一个
	end_request(1);
	do_hd_request();
}

static void recal_intr(void)
{
	if (win_result())
		bad_rw_intr();
	do_hd_request();
}

void do_hd_request(void)
{
	int i,r;
	unsigned int block,dev;
	unsigned int sec,head,cyl;
	unsigned int nsect;

	INIT_REQUEST;	// 宏：repeat 标签；CURRENT 为空就 return；校验 MAJOR 正确、bh 已上锁
	/* 取出请求、做边界检查 */
	dev = MINOR(CURRENT->dev);
	block = CURRENT->sector;
	if (dev >= 5*NR_HD || block+2 > hd[dev].nr_sects) {
		end_request(0);	// 越界的请求直接 end_request(0) 报错并处理下一个
		goto repeat;
	}
	block += hd[dev].start_sect;	// 加上分区起始扇区 → 整盘绝对扇区
	dev /= 5;						// 折算成物理盘号（0 或 1）
	// 把线性绝对扇区号换算成 CHS（柱面/磁头/道内扇区）：
	//   绝对扇区 = (cyl * head数 + 磁头号) * sect + 道内扇区
	// 硬盘控制器是 CHS 接口，命令里要求填柱面号、磁头号、道内扇区号，而请求里给的是“从 0 开始数的第几个扇区”
	// 最终结果在 cyl、head、sec 变量
	__asm__("divl %4":"=a" (block),"=d" (sec):"0" (block),"1" (0),
		"r" (hd_info[dev].sect));
	__asm__("divl %4":"=a" (cyl),"=d" (head):"0" (block),"1" (0),
		"r" (hd_info[dev].head));
	sec++;	// 改成硬盘命令要求的 1 基扇区号
	nsect = CURRENT->nr_sectors;
	// 第一步：首次访问（或出错后 reset 被置 1）时，复位控制器并发送 WIN_SPECIFY
	// 把驱动器参数（柱面/磁头/每道扇区数）告诉控制器。命令完成后硬盘中断调 recal_intr，
	// 再由 recal_intr 重入本函数继续往下走。
	if (reset) {
		reset = 0;					// 清掉标志，下次进来不再做
		recalibrate = 1;			// 标记复位后还要做一次归零（校准）
		reset_hd(CURRENT_DEV);
		return;
	}
	// 第二步：发 WIN_RESTORE 让磁头回到 0 号柱面（复位后位置不确定）。
	// 同样是异步的：发完就返回，等中断后由 recal_intr 重入本函数，此时两个标志都已清零，
	// 才会走到下面真正发 READ/WRITE 的分支。
	if (recalibrate) {
		recalibrate = 0;
		hd_out(dev,hd_info[CURRENT_DEV].sect,0,0,0,
			WIN_RESTORE,&recal_intr);
		return;
	}	
	// 第三步：真正发读/写命令
	if (CURRENT->cmd == WRITE) {
		// 写：发 WIN_WRITE 后控制器请求数据（置 DRQ），CPU 需先把第一个扇区写入数据端口；
		// 之后的每个扇区由 write_intr 在中断里继续写（每次 256 字 = 512B）
		hd_out(dev,nsect,sec,head,cyl,WIN_WRITE,&write_intr);
		// 忙等 DRQ_STAT 置位（控制器准备好接收数据），最多 3000 次
		for(i=0 ; i<3000 && !(r=inb_p(HD_STATUS)&DRQ_STAT) ; i++)
			/* nothing */ ;
		if (!r) {				// 等了 3000 次还没准备好，判为出错
			bad_rw_intr();
			goto repeat;
		}
		port_write(HD_DATA,CURRENT->buffer,256);	// 写第一个扇区（512B）
	} else if (CURRENT->cmd == READ) {
		// 读：发 WIN_READ，控制器读到数据后中断，由 read_intr 从数据端口读走
		hd_out(dev,nsect,sec,head,cyl,WIN_READ,&read_intr);
	} else
		panic("unknown hd-command");
}

// 把硬盘驱动挂到块设备层，并把硬盘用的中断线接通
void hd_init(void)
{
	// 注册硬盘的请求处理函数
	blk_dev[MAJOR_NR].request_fn = DEVICE_REQUEST;
	// 注册硬盘的中断处理函数
	/*
	 * setup.s 重编程 8259A 后，中断向量映射为：
	 * - 主 PIC 的 IRQ0-IRQ7 → 0x20-0x27
	 * - 从 PIC 的 IRQ8-IRQ15 → 0x28-0x2F
	 */
	set_intr_gate(0x2E,&hd_interrupt);
	//  解除主 PIC 的 IRQ2 屏蔽（级联位）和从 PIC 的 IRQ14 屏蔽
	outb_p(inb_p(0x21)&0xfb,0x21);
	outb(inb_p(0xA1)&0xbf,0xA1);
}

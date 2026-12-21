/*
 *  linux/kernel/blk_dev/ll_rw.c
 *
 * (C) 1991 Linus Torvalds
 */

/*
 * This handles all read/write requests to block devices
 */
#include <errno.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>

#include "blk.h"

/*
 * The request-struct contains all necessary data
 * to load a nr of sectors into memory
 */
struct request request[NR_REQUEST];

/*
 * used to wait on when there are no free requests
 */
struct task_struct * wait_for_request = NULL;

/* blk_dev_struct is:
 *	do_request-address
 *	next-request
 */
struct blk_dev_struct blk_dev[NR_BLK_DEV] = {
	{ NULL, NULL },		/* no_dev */
	{ NULL, NULL },		/* dev mem */
	{ NULL, NULL },		/* dev fd */
	{ NULL, NULL },		/* dev hd */
	{ NULL, NULL },		/* dev ttyx */
	{ NULL, NULL },		/* dev tty */
	{ NULL, NULL }		/* dev lp */
};

/*
 * lock_buffer(bh)
 *
 * 给缓冲区加上 I/O 锁（b_lock=1），保护“这段时间内 bh 正在参与磁盘 I/O”这一状态：
 *   1. cli 关中断，避免检查与设置之间被中断打断
 *   2. 若 b_lock 已为 1（别人正在 I/O），sleep_on 睡到 unlock_buffer 里 wake_up 唤醒
 *   3. 否则置 b_lock=1，sti 开中断返回
 * 与之配对的是 unlock_buffer：清 b_lock 并唤醒等待者。
 * 注意：它只是 I/O 互斥，并不阻止持有者直接读写 b_data（那只靠 b_count 逻辑引用）。
 */
static inline void lock_buffer(struct buffer_head * bh)
{
	cli();
	while (bh->b_lock)
		sleep_on(&bh->b_wait);
	bh->b_lock=1;
	sti();
}

static inline void unlock_buffer(struct buffer_head * bh)
{
	if (!bh->b_lock)
		printk("ll_rw_block.c: buffer not locked\n\r");
	bh->b_lock = 0;
	wake_up(&bh->b_wait);
}

/*
 * add-request adds a request to the linked list.
 * It disables interrupts so that it can muck with the
 * request-lists in peace.
 */
static void add_request(struct blk_dev_struct * dev, struct request * req)
{
	struct request * tmp;

	req->next = NULL;
	cli();
	// 请求不一定来自文件系统的 buffer：换页等请求没有 buffer_head，bh 为 NULL
	//（这类请求用 req->waiting 等待完成，见 blk.h 的 struct request 注释），
	// 所以要先判空，否则解引用会空指针崩溃
	if (req->bh)
		req->bh->b_dirt = 0;
	if (!(tmp = dev->current_request)) { 	// 设备当前空闲
		dev->current_request = req;			// 直接成为链表头
		sti();
		(dev->request_fn)();				// 立刻叫驱动干活
		return;
	}
	// 否则按 IN_ORDER 找到插入位置
	// IN_ORDER 顺序：“读优先于写 → 设备号小的优先 → 扇区号小的优先”
	for ( ; tmp->next ; tmp=tmp->next)
		if ((IN_ORDER(tmp,req) ||
		    !IN_ORDER(tmp,tmp->next)) &&
		    IN_ORDER(req,tmp->next))
			break;
	// 插入 tmp 之后
	req->next=tmp->next;
	tmp->next=req;
	sti();
}

static void make_request(int major,int rw, struct buffer_head * bh)
{
	struct request * req;
	int rw_ahead;

/* WRITEA/READA is special case - it is not really needed, so if the */
/* buffer is locked, we just forget about it, else it's a normal read */
	// 预读(READA)/预写(WRITEA)是“顺手做、可有可无”的请求：
	// 记录到 rw_ahead 标志里（后面请求队列满了时也据此直接放弃、不睡眠等待）
	if (rw_ahead = (rw == READA || rw == WRITEA)) {
		if (bh->b_lock)		// 这块正在 I/O，懒得等，直接放弃这次预读/预写
			return;
		if (rw == READA)	// 否则降级成普通 READ / WRITE 走正常流程
			rw = READ;
		else
			rw = WRITE;
	}
	// 参数非法校验
	if (rw!=READ && rw!=WRITE)
		panic("Bad block dev command, must be R/W/RA/WA");
	// 上锁 buffer
	lock_buffer(bh);
	// 写一个不是脏块的 block 或者读一个有有效数据的 block 没意义，直接解锁返回
	// 注意：这里只看 b_uptodate 而不看 b_dirt。一个被改过（b_dirt=1）的 buffer 仍是
	// b_uptodate=1，因此对它发 READ 会被这里直接跳过、不会从磁盘重读——也就是说，
	// 修改过的 buffer 无法用“重新读盘”的办法丢弃修改，只能靠写回或清零 b_uptodate
	//（如 invalidate_buffers 那样）来作废。
	if ((rw == WRITE && !bh->b_dirt) || (rw == READ && bh->b_uptodate)) {
		unlock_buffer(bh);
		return;
	}
repeat:
/* we don't allow the write-requests to fill up the queue completely:
 * we want some room for reads: they take precedence. The last third
 * of the requests are only for reads.
 */
	if (rw == READ)
		req = request+NR_REQUEST;			// 读请求，则从请求数组末尾找空闲位
	else
		req = request+((NR_REQUEST*2)/3);	// 写请求，则从请求数组后 2/3 开始找空闲位
/* find an empty request */
	while (--req >= request)	// 从后往前找
		if (req->dev<0)			// 找到空闲的请求槽位（dev = -1 < 0）
			break;
/* if none found, sleep on new requests: check for rw_ahead */
	if (req < request) {	// 没找到
		if (rw_ahead) {		// 请求是预读写，直接不干返回
			unlock_buffer(bh);
			return;
		}
		sleep_on(&wait_for_request);	// 否则睡眠等
		goto repeat;					// 醒来重新找空闲位
	}
/* fill up the request-info, and add it to the queue */
	// 填充好请求的元信息
	req->dev = bh->b_dev;
	req->cmd = rw;
	req->errors=0;
	req->sector = bh->b_blocknr<<1;	// 一个扇区 512B，一个块 1024B
	req->nr_sectors = 2;			// 读两个扇区，即一个块
	req->buffer = bh->b_data;
	req->waiting = NULL;
	req->bh = bh;
	req->next = NULL;
	// 把请求挂到该设备的请求队列上。major+blk_dev 是指针运算，等价于 &blk_dev[major]，
	// 即第 major 个设备的控制块（里面有它的 request_fn 和 current_request 链表头）。
	add_request(major+blk_dev,req);
}

void ll_rw_block(int rw, struct buffer_head * bh)
{
	unsigned int major;
	// 如果设备号的 MAJOR 不在范围内，或者设备的请求函数没有注册，则报错
	if ((major=MAJOR(bh->b_dev)) >= NR_BLK_DEV ||
	!(blk_dev[major].request_fn)) {
		printk("Trying to read nonexistent block-device\n\r");
		return;
	}
	make_request(major,rw,bh);
}

/*
 * 初始化块设备请求队列 request[NR_REQUEST]
 *
 * 一、为什么需要请求队列
 *   块设备（软盘、硬盘）是慢速单通道设备，同一时刻只能处理一个请求。若上层
 *   bread()/write 直接与驱动对话，并发访问会互相踩踏，且相邻扇区的请求会被
 *   随机顺序执行，磁头来回跑。因此内核在上层文件系统与底层驱动之间加了一层：
 *   全局请求池 + 每设备一条有序链表，由本文件统一调度。
 *
 * 二、数据结构
 *   struct request request[NR_REQUEST];         全局池，NR_REQUEST = 32
 *   struct blk_dev_struct blk_dev[NR_BLK_DEV];  每个 major 设备一个：
 *       request_fn      —— 该设备的"取活函数"（如 do_hd_request）
 *       current_request —— 该设备请求链表的表头
 *   每个 request 描述一次"从某设备某扇区读写若干扇区到某缓冲区"：
 *       dev（-1 表示空闲槽位）、cmd、sector、nr_sectors、buffer、bh、
 *       waiting（等待该请求完成的任务）、next（同一设备链上的下一个请求）
 *
 *   注意：current_request 只是一个表头指针，"下一个是谁"靠 request.next 记录，
 *   二者共同构成链表。正因为如此，一个公共的 request[32] 池可以被切成多条互不
 *   相干的设备链表，插入/删除都是 O(1) 指针操作。
 *
 * 三、请求的来龙去脉
 *   文件系统 bread()/b_dirt
 *     → ll_rw_block()        检查设备号合法、驱动存在
 *     → make_request()       锁 buffer、去重（要写的已不脏 / 要读的已在缓存）、
 *                            找空槽位（读可用满 32 项，写只能用前 2/3，给读留余地；
 *                            槽满则 sleep_on(&wait_for_request)）、填表
 *     → add_request()        cli 保护链表，按 IN_ORDER 插入（读优先于写，
 *                            同命令下设备号小的优先，同设备下扇区号小的优先，
 *                            即电梯算法），设备原本空闲则直接调用 request_fn
 *     → 驱动（do_hd_request 等）用 INIT_REQUEST/CURRENT 取活，发命令给硬件
 *     → 中断到来后 end_request()：解锁 buffer、wake_up 等待者、
 *                            wake_up(&wait_for_request)、dev = -1 归还槽位、
 *                            CURRENT = CURRENT->next 前移
 *
 * 四、本函数的位置
 *   blk_dev_init 只是把 32 个槽位标记为空闲（dev = -1），是一切的前提：
 *       blk_dev_init()   ← 清空请求池
 *       buffer_init()    ← 建缓冲区，之后 bread() 才会产生请求
 *       hd_init()/floppy_init() ← 注册 request_fn、开中断
 *   其他字段（sector、buffer 等）不必初始化，被占用时必然会被写入。
 *   blk_dev[] 的 request_fn 已在定义处静态初始化为 NULL，无需在此清。
 */
void blk_dev_init(void)
{
	int i;

	for (i=0 ; i<NR_REQUEST ; i++) {
		request[i].dev = -1;	// 设备号为 -1 表示该请求项为空
		request[i].next = NULL;	// 请求项链表指针置空
	}
}

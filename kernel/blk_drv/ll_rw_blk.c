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
	if (req->bh)
		req->bh->b_dirt = 0;
	if (!(tmp = dev->current_request)) {
		dev->current_request = req;
		sti();
		(dev->request_fn)();
		return;
	}
	for ( ; tmp->next ; tmp=tmp->next)
		if ((IN_ORDER(tmp,req) ||
		    !IN_ORDER(tmp,tmp->next)) &&
		    IN_ORDER(req,tmp->next))
			break;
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
	if (rw_ahead = (rw == READA || rw == WRITEA)) {
		if (bh->b_lock)
			return;
		if (rw == READA)
			rw = READ;
		else
			rw = WRITE;
	}
	if (rw!=READ && rw!=WRITE)
		panic("Bad block dev command, must be R/W/RA/WA");
	lock_buffer(bh);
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
		req = request+NR_REQUEST;
	else
		req = request+((NR_REQUEST*2)/3);
/* find an empty request */
	while (--req >= request)
		if (req->dev<0)
			break;
/* if none found, sleep on new requests: check for rw_ahead */
	if (req < request) {
		if (rw_ahead) {
			unlock_buffer(bh);
			return;
		}
		sleep_on(&wait_for_request);
		goto repeat;
	}
/* fill up the request-info, and add it to the queue */
	req->dev = bh->b_dev;
	req->cmd = rw;
	req->errors=0;
	req->sector = bh->b_blocknr<<1;
	req->nr_sectors = 2;
	req->buffer = bh->b_data;
	req->waiting = NULL;
	req->bh = bh;
	req->next = NULL;
	add_request(major+blk_dev,req);
}

void ll_rw_block(int rw, struct buffer_head * bh)
{
	unsigned int major;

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

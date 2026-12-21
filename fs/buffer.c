/*
 *  linux/fs/buffer.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 *  'buffer.c' implements the buffer-cache functions. Race-conditions have
 * been avoided by NEVER letting a interrupt change a buffer (except for the
 * data, of course), but instead letting the caller do it. NOTE! As interrupts
 * can wake up a caller, some cli-sti sequences are needed to check for
 * sleep-on-calls. These should be extremely quick, though (I hope).
 */

/*
 * NOTE! There is one discordant note here: checking floppies for
 * disk change. This is where it fits best, I think, as it should
 * invalidate changed floppy-disk-caches.
 */

#include <stdarg.h>
 
#include <linux/config.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>
#include <asm/io.h>

extern int end;
struct buffer_head * start_buffer = (struct buffer_head *) &end;
struct buffer_head * hash_table[NR_HASH];
static struct buffer_head * free_list;
static struct task_struct * buffer_wait = NULL;
int NR_BUFFERS = 0;

static inline void wait_on_buffer(struct buffer_head * bh)
{
	cli();
	while (bh->b_lock)
		sleep_on(&bh->b_wait);
	sti();
}

int sys_sync(void)
{
	int i;
	struct buffer_head * bh;

	sync_inodes();		/* write out inodes into buffers */
	bh = start_buffer;
	for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
		wait_on_buffer(bh);
		if (bh->b_dirt)
			ll_rw_block(WRITE,bh);
	}
	return 0;
}

int sync_dev(int dev)
{
	int i;
	struct buffer_head * bh;

	bh = start_buffer;
	for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
		if (bh->b_dev != dev)
			continue;
		wait_on_buffer(bh);
		if (bh->b_dev == dev && bh->b_dirt)
			ll_rw_block(WRITE,bh);
	}
	sync_inodes();
	bh = start_buffer;
	for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
		if (bh->b_dev != dev)
			continue;
		wait_on_buffer(bh);
		if (bh->b_dev == dev && bh->b_dirt)
			ll_rw_block(WRITE,bh);
	}
	return 0;
}

void inline invalidate_buffers(int dev)
{
	int i;
	struct buffer_head * bh;

	bh = start_buffer;
	for (i=0 ; i<NR_BUFFERS ; i++,bh++) {
		if (bh->b_dev != dev)
			continue;
		wait_on_buffer(bh);
		if (bh->b_dev == dev)
			bh->b_uptodate = bh->b_dirt = 0;
	}
}

/*
 * This routine checks whether a floppy has been changed, and
 * invalidates all buffer-cache-entries in that case. This
 * is a relatively slow routine, so we have to try to minimize using
 * it. Thus it is called only upon a 'mount' or 'open'. This
 * is the best way of combining speed and utility, I think.
 * People changing diskettes in the middle of an operation deserve
 * to loose :-)
 *
 * NOTE! Although currently this is only for floppies, the idea is
 * that any additional removable block-device will use this routine,
 * and that mount/open needn't know that floppies/whatever are
 * special.
 */
void check_disk_change(int dev)
{
	int i;

	if (MAJOR(dev) != 2)
		return;
	if (!floppy_change(dev & 0x03))
		return;
	for (i=0 ; i<NR_SUPER ; i++)
		if (super_block[i].s_dev == dev)
			put_super(super_block[i].s_dev);
	invalidate_inodes(dev);
	invalidate_buffers(dev);
}

#define _hashfn(dev,block) (((unsigned)(dev^block))%NR_HASH)
#define hash(dev,block) hash_table[_hashfn(dev,block)]

/* 从哈希表和 free_list 中移除 bh */
static inline void remove_from_queues(struct buffer_head * bh)
{
/* remove from hash-queue */
	if (bh->b_next)
		bh->b_next->b_prev = bh->b_prev;
	if (bh->b_prev)
		bh->b_prev->b_next = bh->b_next;
	if (hash(bh->b_dev,bh->b_blocknr) == bh)
		hash(bh->b_dev,bh->b_blocknr) = bh->b_next;
/* remove from free list */
	if (!(bh->b_prev_free) || !(bh->b_next_free))
		panic("Free block list corrupted");
	bh->b_prev_free->b_next_free = bh->b_next_free;
	bh->b_next_free->b_prev_free = bh->b_prev_free;
	if (free_list == bh)
		free_list = bh->b_next_free;
}

static inline void insert_into_queues(struct buffer_head * bh)
{
/* put at end of free list */
	bh->b_next_free = free_list;
	bh->b_prev_free = free_list->b_prev_free;
	free_list->b_prev_free->b_next_free = bh;
	free_list->b_prev_free = bh;
/* put the buffer in new hash-queue if it has a device */
	bh->b_prev = NULL;
	bh->b_next = NULL;
	if (!bh->b_dev)
		return;
	bh->b_next = hash(bh->b_dev,bh->b_blocknr);
	hash(bh->b_dev,bh->b_blocknr) = bh;
	bh->b_next->b_prev = bh;
}

/* 在哈希表中查找指定设备和块号对应的 buffer，找不到则返回 NULL */
static struct buffer_head * find_buffer(int dev, int block)
{		
	struct buffer_head * tmp;

	for (tmp = hash(dev,block) ; tmp != NULL ; tmp = tmp->b_next)
		if (tmp->b_dev==dev && tmp->b_blocknr==block)
			return tmp;
	return NULL;
}

/*
 * Why like this, I hear you say... The reason is race-conditions.
 * As we don't lock buffers (unless we are readint them, that is),
 * something might happen to it while we sleep (ie a read-error
 * will force it bad). This shouldn't really happen currently, but
 * the code is ready.
 */

 /* 从哈希表中查找指定设备和块号对应的 buffer，找不到则返回 NULL */
struct buffer_head * get_hash_table(int dev, int block)
{
	struct buffer_head * bh;

	for (;;) {
		// 试图在哈希表里找到指定设备和块号对应的缓冲区
		if (!(bh=find_buffer(dev,block)))
			return NULL;	// 没找到就返回 NULL
		bh->b_count++;	// 找到就先把引用计数加 1，防止被回收
		wait_on_buffer(bh);	// 睡眠等待缓冲区的磁盘 IO 完成（如果正在读写的话）
		// 睡眠醒来之后，检查缓冲区是否仍然是我们想要的那个（可能在睡眠期间被其他进程修改了）
		if (bh->b_dev == dev && bh->b_blocknr == block)
			return bh;	// 是我们想要的那个就返回
		bh->b_count--;	// 不是我们想要的那个就把引用计数减 1，然后继续循环找
	}
}

/*
 * Ok, this is getblk, and it isn't very clear, again to hinder
 * race-conditions. Most of the code is seldom used, (ie repeating),
 * so it should be much more efficient than it looks.
 *
 * The algoritm is changed: hopefully better, and an elusive bug removed.
 */

/*
 * BADNESS(bh) 计算一个缓冲区的“代价分”，用来在空闲链表里挑一个最合适的块来回收复用
 * 代价分 = (脏块 * 2) + 锁定，脏块权重比锁定高
 * 可能值 0~3，越小越好：
 * - 0：干净且未锁 → 直接可用（getblk 里找到 BADNESS==0 就 break）
 * - 1：干净但锁着
 * - 2：脏但没锁
 * - 3：又脏又锁
 */
#define BADNESS(bh) (((bh)->b_dirt<<1)+(bh)->b_lock)
/*
 * getblk(dev, block)
 *
 * 取得指定设备指定块的缓冲区（buffer_head），保证返回的 bh 已被引用（b_count >= 1）。
 * 流程分两路：
 *
 * 1. 命中缓存：get_hash_table 按 (dev, block) 查哈希表，找到就直接返回（b_count 已 ++）。
 * 2. 未命中：遍历 free_list 循环链表，从 b_count==0 的项里挑 BADNESS 最小（最干净、
 *    最不忙）的一块来回收复用：
 *      - 先 wait_on_buffer，等它身上在途的 I/O 完成
 *      - 若它脏（b_dirt），sync_dev 写回磁盘再等一次
 *      - 期间可能被别人抢走（b_count 变了）或别人已经缓存了同一块（find_buffer 命中），
 *        则 goto repeat 重来
 *      - 都通过后，设为 b_count=1、b_dirt=0、b_uptodate=0
 *      - remove_from_queues → 改 b_dev/b_blocknr → insert_into_queues，
 *        即从旧哈希桶摘掉、挂到新哈希桶，并挪到 free_list 末尾
 *
 * 没找到可复用的（全部有引用计数）就 sleep_on(&buffer_wait) 睡等，醒来重来。
 * 注意本函数返回的缓冲区内容未必有效（b_uptodate 可能为 0），由调用者（如 bread）
 * 决定是否发 READ；用完后必须 brelse。
 */
struct buffer_head * getblk(int dev,int block)
{
	struct buffer_head * tmp, * bh;

repeat:
	if (bh = get_hash_table(dev,block))	
		return bh;	// buffer 区里找到了我们想要的 buffer，直接返回
	// 如果 buffer 区里没有，我们就要挑一个 buffer 出来装我们要的 block
	tmp = free_list;
	do {
		if (tmp->b_count)
			continue;		// 这个 buffer 有引用计数，不能拿来用，跳过
		if (!bh || BADNESS(tmp)<BADNESS(bh)) {	// 要么 bh 为 NULL，要么下一个 bh 比当前的 bh 更适合拿来用
			bh = tmp;
			if (!BADNESS(tmp))	// 找到的这个 bh 的 badness 为 0，非常合适，就选它了，直接 break
				break;
		}
/* and repeat until we find something good */
	} while ((tmp = tmp->b_next_free) != free_list);	// 遍历 free_list 这个循环链表直到转完一圈
	// 找了一圈 free_list 都没找到合适的，就先睡眠等待吧
	if (!bh) {
		sleep_on(&buffer_wait);
		// 醒了，再重复去找
		goto repeat;
	}
	// 先等这个 buffer 的正在进行的硬盘 IO 完成（如果有的话）
	wait_on_buffer(bh);
	// 醒来之后，如果这个 buffer 在硬盘 IO 期间被别人用了（引用计数增加），则重新找
	if (bh->b_count)
		goto repeat;
	// 没被别人用，则进一步检查这个 buffer
	while (bh->b_dirt) {	// 如果是脏块，则先写回磁盘
		sync_dev(bh->b_dev);	// 写回
		wait_on_buffer(bh);			// 等待写回
		// 写回醒来后发现，有人用了这个 buffer，则重新找
		if (bh->b_count)
			goto repeat;
	}
/* NOTE!! While we slept waiting for this block, somebody else might */
/* already have added "this" block to the cache. check it */
	// 睡眠等待写回时可能有人已经用了这个 buffer 了，再检查一遍
	if (find_buffer(dev,block))
		goto repeat;
/* OK, FINALLY we know that this buffer is the only one of it's kind, */
/* and that it's unused (b_count=0), unlocked (b_lock=0), and clean */
	// 终于，找到了一个无引用计数、没进行硬盘 IO 的 buffer，设置其元数据
	bh->b_count=1;		// 目前只有当前进程在用
	bh->b_dirt=0;		// 不是脏块
	bh->b_uptodate=0;	// 无有效数据
	// 必须先按旧的 (b_dev, b_blocknr) 把 bh 从旧哈希桶摘掉，才能改 b_dev 和 b_blocknr
	// 否则旧桶链头仍指向 bh，但用新键已算不到旧桶，残留幽灵项会把哈希链搞坏
	remove_from_queues(bh);
	bh->b_dev=dev;
	bh->b_blocknr=block;
	// 用新的键挂进新哈希桶，并重新插到 free_list 末尾
	insert_into_queues(bh);
	return bh;
}

void brelse(struct buffer_head * buf)
{
	if (!buf)
		return;
	wait_on_buffer(buf);
	if (!(buf->b_count--))
		panic("Trying to free free buffer");
	wake_up(&buffer_wait);
}

/*
 * bread() reads a specified block and returns the buffer that contains
 * it. It returns NULL if the block was unreadable.
 */

/* 读取指定设备的指定块并返回其缓冲区，块大小为 1024 字节，函数返回的 buffer_head 中保存着该块的数据 */
struct buffer_head * bread(int dev,int block)
{
	struct buffer_head * bh;

	// 找到一个可用的 buffer
	if (!(bh=getblk(dev,block)))
		panic("bread: getblk returned NULL\n");
	// 如果 buffer 里的数据有效，直接返回（缓存命中）
	if (bh->b_uptodate)
		return bh;
	// buffer 里数据无效，从硬盘里读对应的 block 到 buffer 里
	ll_rw_block(READ,bh);
	// 等待硬盘 IO
	wait_on_buffer(bh);
	// 成功读到数据，返回 bh
	if (bh->b_uptodate)
		return bh;
	brelse(bh);	// 读取失败，不重试，直接释放 bh
	return NULL;	// 返回 NULL
}

#define COPYBLK(from,to) \
__asm__("cld\n\t" \
	"rep\n\t" \
	"movsl\n\t" \
	::"c" (BLOCK_SIZE/4),"S" (from),"D" (to) \
	:"cx","di","si")

/*
 * bread_page reads four buffers into memory at the desired address. It's
 * a function of its own, as there is some speed to be got by reading them
 * all at the same time, not waiting for one to be read, and then another
 * etc.
 */
void bread_page(unsigned long address,int dev,int b[4])
{
	struct buffer_head * bh[4];
	int i;

	for (i=0 ; i<4 ; i++)
		if (b[i]) {
			if (bh[i] = getblk(dev,b[i]))
				if (!bh[i]->b_uptodate)
					ll_rw_block(READ,bh[i]);
		} else
			bh[i] = NULL;
	for (i=0 ; i<4 ; i++,address += BLOCK_SIZE)
		if (bh[i]) {
			wait_on_buffer(bh[i]);
			if (bh[i]->b_uptodate)
				COPYBLK((unsigned long) bh[i]->b_data,address);
			brelse(bh[i]);
		}
}

/*
 * Ok, breada can be used as bread, but additionally to mark other
 * blocks for reading as well. End the argument list with a negative
 * number.
 */
struct buffer_head * breada(int dev,int first, ...)
{
	va_list args;
	struct buffer_head * bh, *tmp;

	va_start(args,first);
	if (!(bh=getblk(dev,first)))
		panic("bread: getblk returned NULL\n");
	if (!bh->b_uptodate)
		ll_rw_block(READ,bh);
	while ((first=va_arg(args,int))>=0) {
		tmp=getblk(dev,first);
		if (tmp) {
			if (!tmp->b_uptodate)
				ll_rw_block(READA,bh);
			tmp->b_count--;
		}
	}
	va_end(args);
	wait_on_buffer(bh);
	if (bh->b_uptodate)
		return bh;
	brelse(bh);
	return (NULL);
}

/*
 * 在低地址内存里切出一块缓冲池，建立 Linux 0.11 的块设备缓冲区管理结构（buffer cache 的元数据 + 数据块），
 * 并把空闲链表和哈希表初始化好
 */
void buffer_init(long buffer_end)
{
	// 先看调用前 main() 已经算好的几个地址（main.c）：
	// end：链接器符号，内核镜像（代码 + 数据 + bss）的末尾地址，内核加载在物理地址 0。
	// buffer_memory_end：缓冲区内存区的上端，根据总内存取 1MB / 2MB / 4MB。
	// main_memory_start：主内存区起点（供 mem_init 管理的空闲页），紧跟在缓冲区（以及可选 ramdisk）之后。
	// buffer_init 在这之间切出两部分，相向生长：
	//  低地址
	//  0x00000  ┌──────────────────────────────┐
	//           │ 内核镜像 (内核代码/数据/bss)   │
	//   &end ──►├──────────────────────────────┤
	//           │ buffer_head[0]  (元数据)       │  ← start_buffer，向上增长
	//           │ buffer_head[1]                │
	//           │ ...                           │
	//           │ buffer_head[n-1]              │
	//           │ (可能有少量剩余空隙)            │
	//           │ 数据块 n-1 (1024B)            │  ← 最低的数据块
	//           │ ...                           │
	//           │ 数据块 1 (1024B)              │
	//           │ 数据块 0 (1024B)              │  ← 最高的数据块，初始 b
	//           │ [640KB~1MB 被跳过: 显存/ROM]   │  (0xA0000 ~ 0xFFFFF)
	// buffer_end ──►└──────────────────────────┘
	//           │ 主内存区（mem_init 标记为空闲页）│
	// 高地址

	struct buffer_head * h = start_buffer; // 向上移动，指向下一个待初始化的 buffer_head
	void * b;							   // 向下移动，指向下一个待分配的数据块
	int i;

	if (buffer_end == 1<<20)
		b = (void *) (640*1024); // 1MB < 内存 <= 6MB 时，缓冲区末端地址 = 1MB，此时缓冲区最高数据块在 640KB，跳过 640KB~1MB 的为显存/ROM 区
	else
		b = (void *) buffer_end; // 否则，缓冲区末端地址 = buffer_memory_end
	// 从两端向中间分配：buffer head 数组向上、block 向下，两者不能重叠；一旦快到碰头就停止。剩下的零头空间就闲置。
	while ( (b -= BLOCK_SIZE) >= ((void *) (h+1)) ) {
		h->b_dev = 0; 				// 0 表示这个 buffer 当前未绑定到任何设备（空闲）
		h->b_dirt = 0;				// 干净，不是脏块
		h->b_count = 0;				// 引用计数为 0，没人使用
		h->b_lock = 0;				// 未加锁
		h->b_uptodate = 0;			// 数据内容无效（还没从磁盘读过）
		h->b_wait = NULL;			// 没有等待该块的任务
		h->b_next = NULL;			// 哈希链指针，暂为空
		h->b_prev = NULL;			// 哈希链指针，暂为空
		h->b_data = (char *) b;		// 指向该缓冲区对应的数据块
		h->b_prev_free = h-1;		// 先按线性双向链表串起来
		h->b_next_free = h+1;
		h++;
		NR_BUFFERS++;
		// 跳过显存/ROM 保留区
		if (b == (void *) 0x100000)
			b = (void *) 0xA0000;
	}
	h--; // 指向最后一个 buffer_head
	// 构建 free_list 为循环链表指向刚刚初始化的 buffer_head 数组
	free_list = start_buffer;
	free_list->b_prev_free = h;
	h->b_next_free = free_list;
	// 清空哈希表：用来按 (b_dev, b_blocknr) 经 _hashfn 定位某个磁盘块在缓存中的 buffer_head，
	// 实现「同一个磁盘块在内存中最多一份缓存」的查找
	for (i=0;i<NR_HASH;i++)
		hash_table[i]=NULL;
}	

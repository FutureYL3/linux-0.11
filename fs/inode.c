/*
 *  linux/fs/inode.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <string.h>
#include <sys/stat.h>

#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <asm/system.h>

struct m_inode inode_table[NR_INODE]={{0,},};

static void read_inode(struct m_inode * inode);
static void write_inode(struct m_inode * inode);

static inline void wait_on_inode(struct m_inode * inode)
{
	cli();
	while (inode->i_lock)
		sleep_on(&inode->i_wait);
	sti();
}

static inline void lock_inode(struct m_inode * inode)
{
	cli();
	while (inode->i_lock)
		sleep_on(&inode->i_wait);
	inode->i_lock=1;
	sti();
}

static inline void unlock_inode(struct m_inode * inode)
{
	inode->i_lock=0;
	wake_up(&inode->i_wait);
}

void invalidate_inodes(int dev)
{
	int i;
	struct m_inode * inode;

	inode = 0+inode_table;
	for(i=0 ; i<NR_INODE ; i++,inode++) {
		wait_on_inode(inode);
		if (inode->i_dev == dev) {
			if (inode->i_count)
				printk("inode in use on removed disk\n\r");
			inode->i_dev = inode->i_dirt = 0;
		}
	}
}

void sync_inodes(void)
{
	int i;
	struct m_inode * inode;

	inode = 0+inode_table;
	for(i=0 ; i<NR_INODE ; i++,inode++) {
		wait_on_inode(inode);
		if (inode->i_dirt && !inode->i_pipe)
			write_inode(inode);
	}
}

/*
 * _bmap(inode, block, create)
 *
 * 把文件内的逻辑块号 block 映射为磁盘块号，支持 MINIX 文件系统的块索引结构：
 *   i_zone[0..6]  直接块
 *   i_zone[7]     一级间接：指向 1 个块，块内 512 个 unsigned short 块号
 *   i_zone[8]     二级间接：指向 1 个块（512 个块号），每个再指向一张放 512 个
 *                 块号的块
 * create 为 0 只查询（bmap），为 1 时若块不存在则分配（create_block）：
 * 分配了新的块号会相应置 i_dirt / i_ctime 或 bh->b_dirt，等待写回。
 * 返回 0 表示该块不存在（或分配失败/读块失败）。
 */
static int _bmap(struct m_inode * inode,int block,int create)
{
	struct buffer_head * bh;
	int i;

	// 文件最大块号是 7 + 512 + 512*512 = 268231；越界说明调用方算错了
	if (block<0)
		panic("_bmap: block<0");
	if (block >= 7+512+512*512)
		panic("_bmap: block>big");
	// 直接块：block 0~6 分别对应 inode 里的 i_zone[0]~i_zone[6]，
	// 这些成员直接保存磁盘块号；需要分配且原来为空时用 new_block 分配新块
	if (block<7) {
		// create 且 i_zone[block] 还没分配：调用 new_block 申请一个磁盘块
		if (create && !inode->i_zone[block])
			if (inode->i_zone[block]=new_block(inode->i_dev)) {
				inode->i_ctime=CURRENT_TIME;	// 修改时间要更新
				inode->i_dirt=1;				// inode 内容变了，要写回
			}
		// 返回该块号（为 0 表示未分配或分配失败）
		return inode->i_zone[block];
	}
	// 一级间接块：block 7~518（减去 7 后为 0~511）。
	// i_zone[7] 指向一个“间接块”，其中存着 512 个 unsigned short 块号
	// （1024B / 2B = 512 项）。每项对应文件里的一个数据块
	block -= 7;
	if (block<512) {
		// 间接块本身还没分配：create 时先分配它（分配后 inode 变脏）
		if (create && !inode->i_zone[7])
			if (inode->i_zone[7]=new_block(inode->i_dev)) {
				inode->i_dirt=1;
				inode->i_ctime=CURRENT_TIME;
			}
		if (!inode->i_zone[7])		// 没有间接块（且不创建）→ 该块不存在
			return 0;
		// 读出间接块（失败返回 0）
		if (!(bh = bread(inode->i_dev,inode->i_zone[7])))
			return 0;
		i = ((unsigned short *) (bh->b_data))[block];	// 间接块里第 block 项 = 数据块号
		// create 且该项为 0（数据块还没分配）：分配新块并把块号填进间接块
		if (create && !i)
			if (i=new_block(inode->i_dev)) {
				((unsigned short *) (bh->b_data))[block]=i;
				bh->b_dirt=1;		// 间接块内容变了，置脏
			}
		brelse(bh);
		return i;					// 0 表示没分配/分配失败
	}
	// 二级间接块：block 最小是 519，减去 7、再减去 512 后为 0~262143。
	// i_zone[8] 指向一个块（二级间接块），里面 512 项指向“一级间接块”，
	// 每个一级间接块再存 512 个数据块号，所以一个 i_zone[8] 管 512*512 块
	block -= 512;
	// 第一层：i_zone[8] 指向的二级间接块本身没分配则 create 时分配
	if (create && !inode->i_zone[8])
		if (inode->i_zone[8]=new_block(inode->i_dev)) {
			inode->i_dirt=1;
			inode->i_ctime=CURRENT_TIME;
		}
	if (!inode->i_zone[8])		// 没有二级间接块 → 该块不存在
		return 0;
	if (!(bh=bread(inode->i_dev,inode->i_zone[8])))
		return 0;
	// 第一层取第 block>>9 项（即 block/512）→ 得到一级间接块的块号
	i = ((unsigned short *)bh->b_data)[block>>9];
	if (create && !i)
		if (i=new_block(inode->i_dev)) {
			((unsigned short *) (bh->b_data))[block>>9]=i;
			bh->b_dirt=1;
		}
	brelse(bh);
	if (!i)						// 一级间接块不存在 → 该块不存在
		return 0;
	// 第二层：读那张一级间接块，再取其中第 block&511 项 → 真正的数据块号
	if (!(bh=bread(inode->i_dev,i)))
		return 0;
	i = ((unsigned short *)bh->b_data)[block&511];
	if (create && !i)
		if (i=new_block(inode->i_dev)) {
			((unsigned short *) (bh->b_data))[block&511]=i;
			bh->b_dirt=1;
		}
	brelse(bh);
	return i;
}

/* 把文件内的逻辑块号 block 映射为磁盘块号 */
int bmap(struct m_inode * inode,int block)
{
	return _bmap(inode,block,0);
}

int create_block(struct m_inode * inode, int block)
{
	return _bmap(inode,block,1);
}
		
/*
 * 释放对内存 inode 的一次引用（iget 的逆操作）。
 * 普通情况只做 i_count--；当引用计数降到 0 时执行善后：
 *   - 管道 inode：释放数据页
 *   - 未关联设备的 inode：仅减计数
 *   - 块设备 inode：先同步该设备的缓存
 *   - 硬链接数为 0：truncate 释放数据块 + free_inode 释放磁盘 inode
 *   - 脏 inode：write_inode 写回磁盘
 * 计数归 0 后 inode 仍留在 inode_table 中作为缓存，供后续 iget 命中或 get_empty_inode 回收。
 */
void iput(struct m_inode * inode)
{
	if (!inode)
		return;
	wait_on_inode(inode);	// 若该 inode 正在被读写（i_lock），等解锁
	if (!inode->i_count)
		panic("iput: trying to free free inode");
	if (inode->i_pipe) {	// 管道 inode：纯内存，无对应磁盘 inode
		wake_up(&inode->i_wait);	// 唤醒等待管道数据的读/写者
		if (--inode->i_count)	// 还有另一端（读端或写端）引用，保留
			return;
		free_page(inode->i_size);	// 释放管道环形缓冲区所在的物理页
		inode->i_count=0;
		inode->i_dirt=0;
		inode->i_pipe=0;
		return;
	}
	if (!inode->i_dev) {	// 未关联任何设备的 inode（如预留空槽）
		inode->i_count--;
		return;
	}
	if (S_ISBLK(inode->i_mode)) {	// 块设备 inode：i_zone[0] 是设备号
		sync_dev(inode->i_zone[0]);	// 先把该设备的脏 inode/buffer 写回磁盘
		wait_on_inode(inode);
	}
repeat:
	if (inode->i_count>1) {	// 还有其他引用（pwd/root/filp/挂载点等），只减计数
		inode->i_count--;
		return;
	}
	if (!inode->i_nlinks) {	// 最后一个引用且已无目录项指向 → 删除文件
		truncate(inode);	// 释放文件占用的数据块（清数据块位图）
		free_inode(inode);	// 释放磁盘 inode（清 inode 位图并清空内存结构）
		return;
	}
	if (inode->i_dirt) {	// 有未写盘的修改，先写回
		write_inode(inode);	/* we can sleep - so do again */
		wait_on_inode(inode);
		goto repeat;	// 睡眠期间状态可能变化（如又被 iget 引用），重新判断
	}
	inode->i_count--;	// 计数归 0，inode 仍留在缓存表里等待复用
	return;
}

/* 
 * 在内存 inode 表 inode_table[NR_INODE] 中分配一个空闲的 m_inode 槽位，
 * 并把它初始化好返回给调用者。
 */
struct m_inode * get_empty_inode(void)
{
	struct m_inode * inode;
	static struct m_inode * last_inode = inode_table;	// 上次扫描到的位置，环形续扫，近似 LRU
	int i;

	do {
		inode = NULL;
		for (i = NR_INODE; i ; i--) {	// 最多扫完整个 inode_table（32 项）
			if (++last_inode >= inode_table + NR_INODE)
				last_inode = inode_table;	// 到末尾回绕到表头
			if (!last_inode->i_count) {	// 引用计数为 0 的槽位才可复用
				inode = last_inode;
				if (!inode->i_dirt && !inode->i_lock)	// 优先选干净且未上锁的
					break;
			}
		}
		if (!inode) {	// 所有槽位都被引用，无空闲 inode
			for (i=0 ; i<NR_INODE ; i++)
				printk("%04x: %6d\t",inode_table[i].i_dev,
					inode_table[i].i_num);
			panic("No free inodes in mem");
		}
		wait_on_inode(inode);	// 若该槽正在被读写（i_lock），等待解锁
		while (inode->i_dirt) {	// 脏 inode 必须先写回磁盘，不能直接覆盖
			write_inode(inode);
			wait_on_inode(inode);
		}
	} while (inode->i_count);	// 等待期间可能被其他任务抢占，被抢则重新扫描
	memset(inode,0,sizeof(*inode));	// 清零旧内容，作为空白槽位复用
	inode->i_count = 1;	// 标记为已分配，防止并发调用者再次选中
	return inode;
}

struct m_inode * get_pipe_inode(void)
{
	struct m_inode * inode;

	if (!(inode = get_empty_inode()))
		return NULL;
	if (!(inode->i_size=get_free_page())) {
		inode->i_count = 0;
		return NULL;
	}
	inode->i_count = 2;	/* sum of readers/writers */
	PIPE_HEAD(*inode) = PIPE_TAIL(*inode) = 0;
	inode->i_pipe = 1;
	return inode;
}

// iget 与 read_inode 的关系：iget 是入口，先查 inode_table 缓存，
// 命中则 i_count++ 返回；未命中才占空槽并调用 read_inode 从磁盘加载
struct m_inode * iget(int dev,int nr)
{
	struct m_inode * inode, * empty;

	if (!dev)
		panic("iget with dev==0");
	empty = get_empty_inode();
	inode = inode_table;
	while (inode < NR_INODE+inode_table) {
		// 尝试在 inode 表缓存里找 dev 和 nr 对应的 inode 缓存
		if (inode->i_dev != dev || inode->i_num != nr) {
			inode++;
			continue;
		}
		// 找到了，如果被上锁了（正在读或写），睡眠等待
		wait_on_inode(inode);
		// 醒来了，可能已经被别人复用或更改了，再次确认
		if (inode->i_dev != dev || inode->i_num != nr) {
			inode = inode_table;	// 确实不能再用了，重新扫描
			continue;
		}
		inode->i_count++;	// 增加引用计数，不能被回收
		// 若该 inode 是挂载点（i_mount=1），则要做“换乘”：
		// 调用者想拿的是挂载点目录，但按 Unix 语义应返回被挂载文件系统的根 inode
		if (inode->i_mount) {
			int i;

			// 反查超级块数组：哪个文件系统的 s_imount 指向这个挂载点 inode
			for (i = 0 ; i<NR_SUPER ; i++)
				if (super_block[i].s_imount==inode)
					break;
			if (i >= NR_SUPER) {
				// 状态不一致：标了 i_mount 却找不到对应超级块
				// 打印警告，归还预留空槽，把该 inode 当普通目录返回
				printk("Mounted inode hasn't got sb\n");
				if (empty)
					iput(empty);
				return inode;
			}
			iput(inode);			// 归还刚拿到的挂载点 inode 引用
			dev = super_block[i].s_dev;	// 设备切换为被挂载文件系统的设备
			nr = ROOT_INO;			// inode 号切换为该文件系统的根 inode (1)
			inode = inode_table;		// 回到表头，按新的 (dev, nr) 重新扫描
			continue;
		}
		// 找到了缓存，把刚刚申请的空槽放回
		if (empty)
			iput(empty);
		return inode;
	}
	// 并没有找到缓存，则要从磁盘上读
	if (!empty)
		return (NULL);	// 没有槽位，返回 NULL 失败
	inode=empty;
	inode->i_dev = dev;
	inode->i_num = nr;
	read_inode(inode);	// 从磁盘上读 inode
	return inode;
}

// read_inode 是 iget 的“慢路径”私有子程序（static，仅 iget 一处调用）：
// 只负责按 (i_dev,i_num) 算块号、bread 读入 d_inode 拷进 m_inode，
// 不查缓存也不改 i_count
static void read_inode(struct m_inode * inode)
{
	struct super_block * sb;
	struct buffer_head * bh;
	int block;

	lock_inode(inode);	// 上锁
	// 读这个 inode 对应设备的超级块
	if (!(sb=get_super(inode->i_dev)))
		panic("trying to read inode without dev");
	block = 2 + sb->s_imap_blocks + sb->s_zmap_blocks +
		(inode->i_num-1)/INODES_PER_BLOCK;	// 算这个 inode 在第几个块上
	// 把这个块读出来
	if (!(bh=bread(inode->i_dev,block)))
		panic("unable to read i-node block");
	// 通过这个 inode 在块内的偏移来读出这个 inode
	*(struct d_inode *)inode =
		((struct d_inode *)bh->b_data)
			[(inode->i_num-1)%INODES_PER_BLOCK];
	brelse(bh);			// 释放 buffer 引用计数
	unlock_inode(inode);	// 释放锁
}

static void write_inode(struct m_inode * inode)
{
	struct super_block * sb;
	struct buffer_head * bh;
	int block;

	lock_inode(inode);
	if (!inode->i_dirt || !inode->i_dev) {
		unlock_inode(inode);
		return;
	}
	if (!(sb=get_super(inode->i_dev)))
		panic("trying to write inode without device");
	block = 2 + sb->s_imap_blocks + sb->s_zmap_blocks +
		(inode->i_num-1)/INODES_PER_BLOCK;
	if (!(bh=bread(inode->i_dev,block)))
		panic("unable to read i-node block");
	((struct d_inode *)bh->b_data)
		[(inode->i_num-1)%INODES_PER_BLOCK] =
			*(struct d_inode *)inode;
	bh->b_dirt=1;
	inode->i_dirt=0;
	brelse(bh);
	unlock_inode(inode);
}

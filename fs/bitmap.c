/*
 *  linux/fs/bitmap.c
 *
 *  (C) 1991  Linus Torvalds
 */

/* bitmap.c contains the code that handles the inode and block bitmaps */
#include <string.h>

#include <linux/sched.h>
#include <linux/kernel.h>

#define clear_block(addr) \
__asm__("cld\n\t" \
	"rep\n\t" \
	"stosl" \
	::"a" (0),"c" (BLOCK_SIZE/4),"D" ((long) (addr)):"cx","di")

#define set_bit(nr,addr) ({\
register int res __asm__("ax"); \
__asm__ __volatile__("btsl %2,%3\n\tsetb %%al": \
"=a" (res):"0" (0),"r" (nr),"m" (*(addr))); \
res;})

#define clear_bit(nr,addr) ({\
register int res __asm__("ax"); \
__asm__ __volatile__("btrl %2,%3\n\tsetnb %%al": \
"=a" (res):"0" (0),"r" (nr),"m" (*(addr))); \
res;})

#define find_first_zero(addr) ({ \
int __res; \
__asm__("cld\n" \
	"1:\tlodsl\n\t" \
	"notl %%eax\n\t" \
	"bsfl %%eax,%%edx\n\t" \
	"je 2f\n\t" \
	"addl %%edx,%%ecx\n\t" \
	"jmp 3f\n" \
	"2:\taddl $32,%%ecx\n\t" \
	"cmpl $8192,%%ecx\n\t" \
	"jl 1b\n" \
	"3:" \
	:"=c" (__res):"c" (0),"S" (addr):"ax","dx","si"); \
__res;})

void free_block(int dev, int block)
{
	struct super_block * sb;
	struct buffer_head * bh;

	if (!(sb = get_super(dev)))
		panic("trying to free block on nonexistent device");
	if (block < sb->s_firstdatazone || block >= sb->s_nzones)
		panic("trying to free block not in datazone");
	bh = get_hash_table(dev,block);
	if (bh) {
		if (bh->b_count != 1) {
			printk("trying to free block (%04x:%d), count=%d\n",
				dev,block,bh->b_count);
			return;
		}
		bh->b_dirt=0;
		bh->b_uptodate=0;
		brelse(bh);
	}
	block -= sb->s_firstdatazone - 1 ;
	if (clear_bit(block&8191,sb->s_zmap[block/8192]->b_data)) {
		printk("block (%04x:%d) ",dev,block+sb->s_firstdatazone-1);
		panic("free_block: bit already cleared");
	}
	sb->s_zmap[block/8192]->b_dirt = 1;
}

/*
 * new_block(dev)
 *
 * 在设备 dev 的文件系统里分配一个新的数据块：从超级块的数据块位图
 * （s_zmap[] 指向的位图块）里找一个为 0 的位，置 1 后据此算出磁盘块号，
 * 取该块的缓冲区并清零返回块号；失败返回 0。
 */
int new_block(int dev)
{
	struct buffer_head * bh;
	struct super_block * sb;
	int i,j;

	if (!(sb = get_super(dev)))
		panic("trying to get new block from nonexistant device");
	// 在数据块位图里找第一个空闲位（0=空闲，1=已用）：
	// s_zmap[] 最多 8 个位图块，每块 1024B = 8192 位；
	// j = 块内位号(0~8191)，i = 第几个位图块；find_first_zero 返回 8192 表示本块满
	j = 8192;
	for (i=0 ; i<8 ; i++)
		if (bh=sb->s_zmap[i])			// 该位图块已缓存在内存
			if ((j=find_first_zero(bh->b_data))<8192)	// 块内找到空位就跳出
				break;
	if (i>=8 || !bh || j>=8192)		// 8 个位图块全满，或没有可用的位图块
		return 0;
	if (set_bit(j,bh->b_data))			// 把该位设为 1（已用）；本来已是 1 说明状态不一致
		panic("new_block: bit already set");
	bh->b_dirt = 1;						// 位图块被修改，置脏，等待写回磁盘
	// 位图里的位号 → 文件系统的块号：
	// 位图的第 1 位(0 号位)对应文件系统第一个数据块，即 s_firstdatazone；
	// 所以  块号 = j + i*8192 + s_firstdatazone - 1
	j += i*8192 + sb->s_firstdatazone-1;
	if (j >= sb->s_nzones)				// 超出文件系统总块数，分配失败
		return 0;
	// 取该块在缓冲区缓存中的 buffer_head（不在缓存就按需要分配一个），
	// 并把这 1024 字节清零（新分配的数据块内容必须全 0）
	if (!(bh=getblk(dev,j)))
		panic("new_block: cannot get block");
	if (bh->b_count != 1)
		panic("new block: count is != 1");	// 不该被别处引用
	clear_block(bh->b_data);			// 全清零
	bh->b_uptodate = 1;					// 内容有效（现在全是 0 了，不用读盘）
	bh->b_dirt = 1;						// 需要写回磁盘
	brelse(bh);							// 释放引用（块号已返回，调用者之后自己 bread/getblk）
	return j;
}

void free_inode(struct m_inode * inode)
{
	struct super_block * sb;
	struct buffer_head * bh;

	if (!inode)
		return;
	if (!inode->i_dev) {
		memset(inode,0,sizeof(*inode));
		return;
	}
	if (inode->i_count>1) {
		printk("trying to free inode with count=%d\n",inode->i_count);
		panic("free_inode");
	}
	if (inode->i_nlinks)
		panic("trying to free inode with links");
	if (!(sb = get_super(inode->i_dev)))
		panic("trying to free inode on nonexistent device");
	if (inode->i_num < 1 || inode->i_num > sb->s_ninodes)
		panic("trying to free inode 0 or nonexistant inode");
	if (!(bh=sb->s_imap[inode->i_num>>13]))
		panic("nonexistent imap in superblock");
	if (clear_bit(inode->i_num&8191,bh->b_data))
		printk("free_inode: bit already cleared.\n\r");
	bh->b_dirt = 1;
	memset(inode,0,sizeof(*inode));
}

/*
 * new_inode(dev)
 *
 * 在设备 dev 的文件系统里分配一个新的 inode：从超级块的 inode 位图（s_imap[]
 * 指向的位图块）里找一个为 0 的位，置 1 并据此算出 inode 号，再填入内存
 * m_inode 的基本字段返回。失败返回 NULL。调用者拿到后还需要填 i_mode/i_size 等。
 */
struct m_inode * new_inode(int dev)
{
	struct m_inode * inode;
	struct super_block * sb;
	struct buffer_head * bh;
	int i,j;

	// 1. 从全局 inode_table（内存 inode 缓存，NR_INODE=32 项）中取一个空闲槽位；
	//    取不到（全部被占用）就返回 NULL，表示创建 inode 失败
	if (!(inode=get_empty_inode()))
		return NULL;
	// 2. 取得该设备对应的超级块（read_super 时已把 inode 位图块读进内存并挂在
	//    sb->s_imap[] 上），找不到说明设备未挂载，属于内核状态错误
	if (!(sb = get_super(dev)))
		panic("new_inode with unknown device");
	// 3. 在 inode 位图里找第一个为 0 的位（0 = 未使用，1 = 已分配）：
	//    s_imap[] 最多 8 个位图块，每块 1024 字节 = 8192 位；
	//    j = 找到的块内位号(0~8191)，i = 第几个位图块；
	//    find_first_zero 返回 8192 表示本块没有空位，继续下一个块
	j = 8192;
	for (i=0 ; i<8 ; i++)
		if (bh=sb->s_imap[i])				// 该位图块已缓存在内存中
			if ((j=find_first_zero(bh->b_data))<8192)	// 本块内找到空位就跳出
				break;
	// 4. 没有可用的空位：没有位图块 / 8 个块全满(j>=8192) /
	//    换算出的 inode 号超过该文件系统 inode 总数 sb->s_ninodes
	if (!bh || j >= 8192 || j+i*8192 > sb->s_ninodes) {
		iput(inode);			// 归还刚拿的空 inode 槽位
		return NULL;
	}
	// 5. 把该位设为 1（标记已分配）；若本来就是 1 说明位图与状态不一致，直接 panic
	if (set_bit(j,bh->b_data))
		panic("new_inode: bit already set");
	bh->b_dirt = 1;				// 位图块被改了，置脏，等待写回磁盘
	// 6. 填新 inode 的基本字段（i_mode/i_size 等由调用者随后填）
	inode->i_count=1;		// 引用计数=1：当前调用者持有这份引用
	inode->i_nlinks=1;		// 初始硬链接数为 1
	inode->i_dev=dev;		// 所在设备
	inode->i_uid=current->euid;	// 属主 = 当前进程的有效 uid
	inode->i_gid=current->egid;	// 属组 = 当前进程的有效 gid
	inode->i_dirt=1;		// 内存 inode 也要写回
	inode->i_num = j + i*8192;	// inode 号 = 位号 + 第几个位图块 × 8192
	inode->i_mtime = inode->i_atime = inode->i_ctime = CURRENT_TIME;	// 三个时间戳都设为当前时间
	return inode;
}

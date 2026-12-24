/*
 *  linux/fs/file_dev.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <errno.h>
#include <fcntl.h>

#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/segment.h>

#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))

/*
 * file_read(inode, filp, buf, count)
 *
 * 从普通文件 inode 的当前偏移 filp->f_pos 读最多 count 字节到用户缓冲区 buf，
 * 返回实际读到的字节数（一个字节都没读到返回 -ERROR）。
 * 循环按块读取：每次用 bmap 把当前逻辑块映射为磁盘块号，存在则 bread 读出，
 * 拷出本块剩余部分的数据到用户空间，并推进 filp->f_pos；块未分配（bmap 返回 0）
 * 视为稀疏空洞，填 0。读到文件尾由调用者（sys_read）事先截断 count 保证。
 */
int file_read(struct m_inode * inode, struct file * filp, char * buf, int count)
{
	int left,chars,nr;
	struct buffer_head * bh;

	if ((left=count)<=0)
		return 0;					// 读 0 字节，直接返回 0
	// 还有 left 字节要读：逐块进行
	while (left) {
		// 取当前文件偏移对应的块，如果返回 0，表示当前位置对应的逻辑块没分配（稀疏文件的“空洞”）
		if (nr = bmap(inode,(filp->f_pos)/BLOCK_SIZE)) {
			// 有块号：读入该块（读失败就跳出循环，返回已读部分）
			if (!(bh=bread(inode->i_dev,nr)))
				break;
		} else
			bh = NULL;				// 没有块 → 空洞，后面填 0
		// 算当前文件在目前块里还有多少内容可读
		nr = filp->f_pos % BLOCK_SIZE;	// 块内偏移
		// 本次最多读 min(本块剩余, 还需要的字节数)
		chars = MIN( BLOCK_SIZE-nr , left );
		// 递增文件偏移
		filp->f_pos += chars;
		// 更新剩余要读的字节数
		left -= chars;
		if (bh) {
			// 块存在：p 指向块内偏移 nr 处，拷 chars 个字节到用户 buf
			// （用 put_fs_byte 是因为 buf 在用户态，通过 fs 段访问）
			char * p = nr + bh->b_data;
			while (chars-->0)
				put_fs_byte(*(p++),buf++);
			brelse(bh);			// 归还缓冲区引用计数
		} else {
			// bh 为 NULL：文件当前位置对应的逻辑块没分配（稀疏文件的“空洞”），
			// 按约定这些字节读出来全是 0
			while (chars-->0)
				put_fs_byte(0,buf++);
		}
	}
	inode->i_atime = CURRENT_TIME;		// 读即访问，更新访问时间
	// 返回实际读到的字节数 = count - left；一个都没读到时返回负码 -ERROR
	return (count-left)?(count-left):-ERROR;
}

/*
 * file_write(inode, filp, buf, count)
 *
 * 把用户缓冲区 buf 的 count 个字节写进普通文件 inode，返回实际写入的字节数
 * （一个字节都没写入返回 -1）。写按块进行：每次取得/分配当前偏移所在的
 * 逻辑块（create_block），把数据写入块内，置脏等待写回；跨块自动继续，
 * 必要时扩大 inode->i_size。
 * 若打开时带 O_APPEND，则写入位置总是从文件末尾（inode->i_size）开始，
 * 且不改变 filp->f_pos；否则从 filp->f_pos 开始并推进它。
 */
int file_write(struct m_inode * inode, struct file * filp, char * buf, int count)
{
	off_t pos;					// 本次写入的起始偏移
	int block,c;
	struct buffer_head * bh;
	char * p;
	int i=0;					// 已写入的字节数

/*
 * ok, append may not work when many processes are writing at the same time
 * but so what. That way leads to madness anyway.
 */
	// 决定起始偏移：O_APPEND 时从文件末尾追加（注意并发写时可能有竞争，0.11 不处理）
	if (filp->f_flags & O_APPEND)
		pos = inode->i_size;
	else
		pos = filp->f_pos;
	// 循环直到写完 count 字节或出错
	while (i<count) {
		// 取 pos 所在逻辑块；不存在则分配新块（可能分配失败返回 0 → 跳出）
		if (!(block = create_block(inode,pos/BLOCK_SIZE)))
			break;
		// 读出该数据块（create_block 只给块号；还要经缓冲区读/建 buffer_head）
		if (!(bh=bread(inode->i_dev,block)))
			break;
		c = pos % BLOCK_SIZE;			// 本块内偏移
		p = c + bh->b_data;				// 块内写指针
		bh->b_dirt = 1;					// 块内容将变化，置脏，等写回
		c = BLOCK_SIZE-c;				// 本块剩余空间
		if (c > count-i) c = count-i;	// 不超过本次还要写的字节数
		pos += c;						// 推进写入位置
		// 写到了原文件末尾之后：扩大文件大小，inode 置脏
		if (pos > inode->i_size) {
			inode->i_size = pos;
			inode->i_dirt = 1;
		}
		i += c;							// 累计已写入
		// 从用户缓冲区拷 c 个字节进来（get_fs_byte 走 fs 段读用户内存）
		while (c-->0)
			*(p++) = get_fs_byte(buf++);
		brelse(bh);						// 归还缓冲区引用
	}
	inode->i_mtime = CURRENT_TIME;		// 修改时间
	// 非追加模式：把文件读写位置推进到写后的 pos；追加模式不改 f_pos（保持原值）
	if (!(filp->f_flags & O_APPEND)) {
		filp->f_pos = pos;
		inode->i_ctime = CURRENT_TIME;
	}
	return (i?i:-1);					// 返回写入字节数；一个没写返回 -1
}

/*
 *  linux/fs/pipe.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <signal.h>

#include <linux/sched.h>
#include <linux/mm.h>	/* for get_free_page */
#include <asm/segment.h>

/*
 * read_pipe(inode, buf, count)
 *
 * 从管道读最多 count 字节到用户缓冲区 buf，返回实际读到的字节数。
 *
 * 管道的实现在 inode 上“借用”了几个字段：
 *   inode->i_size   : 存的是那块 4KB 管道缓冲区页的物理地址（不是文件大小！）
 *   inode->i_zone[0]: PIPE_HEAD，写指针（下一个写入位置，取值 0~4095）
 *   inode->i_zone[1]: PIPE_TAIL，读指针（下一个读出位置，取值 0~4095）
 *   inode->i_count  : 引用数；2 表示读写两端都还开着，1 表示只剩一端
 * 缓冲区是环形缓冲区，head/tail 都用 & (PAGE_SIZE-1) 回绕；
 * PIPE_SIZE(inode) = (head - tail) & (PAGE_SIZE-1) 即当前可读字节数。
 */
int read_pipe(struct m_inode * inode, char * buf, int count)
{
	int chars, size, read = 0;

	// 外层循环：count 是还要读的字节数，read 是已经读出的累计数
	while (count>0) {
		// 内层：等管道里有数据。PIPE_SIZE 为 0 表示管道空
		while (!(size=PIPE_SIZE(*inode))) {
			// 先唤醒可能等在管道上的写者（有读端腾出空间了/管道空着）
			wake_up(&inode->i_wait);
			// 写端已全部关闭（引用数不再是 2，只剩读端这一份引用）：
			// 管道不会有新数据了，返回已读到的字节数（若一个没读就是 0，即 EOF）
			if (inode->i_count != 2) /* are there any writers? */
				return read;
			// 否则睡眠等待写者写数据 / 唤醒（sleep_on 会把自己挂到 i_wait 链上）
			sleep_on(&inode->i_wait);
		}
		// 本次最多能连续读多少：从 tail 到缓冲区末尾（不跨回绕点）
		chars = PAGE_SIZE-PIPE_TAIL(*inode);
		if (chars > count)		// 不超过用户要求的字节数
			chars = count;
		if (chars > size)		// 也不超过管道里已有的数据量
			chars = size;
		count -= chars;			// 剩余要读的
		read += chars;			// 已读累计
		size = PIPE_TAIL(*inode);	// 本次读取的起始位置（缓冲区页内偏移）
		PIPE_TAIL(*inode) += chars;	// 移动读指针
		PIPE_TAIL(*inode) &= (PAGE_SIZE-1);	// 回绕（0xFFFFF → 0 余）
		// 把 chars 个字节从管道页拷到用户缓冲区 buf（经 put_fs_byte，走 FS 段）
		while (chars-->0)
			put_fs_byte(((char *)inode->i_size)[size++],buf++);
	}
	// 读完了，唤醒可能因为管道满而睡着的写者
	wake_up(&inode->i_wait);
	return read;
}
	
int write_pipe(struct m_inode * inode, char * buf, int count)
{
	int chars, size, written = 0;

	while (count>0) {
		while (!(size=(PAGE_SIZE-1)-PIPE_SIZE(*inode))) {
			wake_up(&inode->i_wait);
			if (inode->i_count != 2) { /* no readers */
				current->signal |= (1<<(SIGPIPE-1));
				return written?written:-1;
			}
			sleep_on(&inode->i_wait);
		}
		chars = PAGE_SIZE-PIPE_HEAD(*inode);
		if (chars > count)
			chars = count;
		if (chars > size)
			chars = size;
		count -= chars;
		written += chars;
		size = PIPE_HEAD(*inode);
		PIPE_HEAD(*inode) += chars;
		PIPE_HEAD(*inode) &= (PAGE_SIZE-1);
		while (chars-->0)
			((char *)inode->i_size)[size++]=get_fs_byte(buf++);
	}
	wake_up(&inode->i_wait);
	return written;
}

int sys_pipe(unsigned long * fildes)
{
	struct m_inode * inode;
	struct file * f[2];
	int fd[2];
	int i,j;

	j=0;
	for(i=0;j<2 && i<NR_FILE;i++)
		if (!file_table[i].f_count)
			(f[j++]=i+file_table)->f_count++;
	if (j==1)
		f[0]->f_count=0;
	if (j<2)
		return -1;
	j=0;
	for(i=0;j<2 && i<NR_OPEN;i++)
		if (!current->filp[i]) {
			current->filp[ fd[j]=i ] = f[j];
			j++;
		}
	if (j==1)
		current->filp[fd[0]]=NULL;
	if (j<2) {
		f[0]->f_count=f[1]->f_count=0;
		return -1;
	}
	if (!(inode=get_pipe_inode())) {
		current->filp[fd[0]] =
			current->filp[fd[1]] = NULL;
		f[0]->f_count = f[1]->f_count = 0;
		return -1;
	}
	f[0]->f_inode = f[1]->f_inode = inode;
	f[0]->f_pos = f[1]->f_pos = 0;
	f[0]->f_mode = 1;		/* read */
	f[1]->f_mode = 2;		/* write */
	put_fs_long(fd[0],0+fildes);
	put_fs_long(fd[1],1+fildes);
	return 0;
}

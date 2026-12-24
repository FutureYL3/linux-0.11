/*
 *  linux/fs/read_write.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <sys/stat.h>
#include <errno.h>
#include <sys/types.h>

#include <linux/kernel.h>
#include <linux/sched.h>
#include <asm/segment.h>

extern int rw_char(int rw,int dev, char * buf, int count, off_t * pos);
extern int read_pipe(struct m_inode * inode, char * buf, int count);
extern int write_pipe(struct m_inode * inode, char * buf, int count);
extern int block_read(int dev, off_t * pos, char * buf, int count);
extern int block_write(int dev, off_t * pos, char * buf, int count);
extern int file_read(struct m_inode * inode, struct file * filp,
		char * buf, int count);
extern int file_write(struct m_inode * inode, struct file * filp,
		char * buf, int count);

/*
 * sys_lseek(fd, offset, origin)
 *
 * lseek 系统调用：调整文件描述符 fd 对应的读写位置 file->f_pos，返回新的偏移；
 * 失败返回负错误码。
 *   origin: 0 = 从文件开头算(SEEK_SET)、1 = 从当前位置算(SEEK_CUR)、
 *           2 = 从文件末尾算(SEEK_END)
 *   offset: 相对 origin 的偏移，可为负（但不能让结果 <0）
 * 限制：fd 必须合法且已打开；管道（i_pipe）不能 lseek（返回 -ESPIPE）；
 * 只有主设备号在 1~3（ramdisk/软盘/硬盘，IS_SEEKABLE）的设备才算可寻址。
 */
int sys_lseek(unsigned int fd,off_t offset, int origin)
{
	struct file * file;
	int tmp;

	// fd 越界 / 没打开 / inode 无效 / 设备不可寻址（如字符设备、pipe）
	if (fd >= NR_OPEN || !(file=current->filp[fd]) || !(file->f_inode)
	   || !IS_SEEKABLE(MAJOR(file->f_inode->i_dev)))
		return -EBADF;
	// 管道不支持位置移动
	if (file->f_inode->i_pipe)
		return -ESPIPE;
	switch (origin) {
		case 0:						// SEEK_SET：从文件开头
			if (offset<0) return -EINVAL;
			file->f_pos=offset;
			break;
		case 1:						// SEEK_CUR：从当前位置
			if (file->f_pos+offset<0) return -EINVAL;	// 不能移到负位置
			file->f_pos += offset;
			break;
		case 2:						// SEEK_END：从文件末尾（i_size）
			if ((tmp=file->f_inode->i_size+offset) < 0)
				return -EINVAL;
			file->f_pos = tmp;
			break;
		default:
			return -EINVAL;			// origin 非法
	}
	return file->f_pos;				// 返回新位置
}

/*
 * sys_read(fd, buf, count)
 *
 * read 系统调用：从 fd 读最多 count 字节到用户缓冲区 buf，返回实际读到的字节数，
 * 失败返回负错误码。先做参数校验和用户缓冲区写时验证，再按 inode 类型分派：
 *   管道     → read_pipe（f_mode bit0 表示是读端）
 *   字符设备 → rw_char（i_zone[0] 存设备号，major 决定驱动）
 *   块设备   → block_read（按字节偏移读原始块）
 *   普通文件/目录 → 截断到文件末尾后用 file_read（目录也能"读"原始目录项）
 */
int sys_read(unsigned int fd,char * buf,int count)
{
	struct file * file;
	struct m_inode * inode;

	if (fd>=NR_OPEN || count<0 || !(file=current->filp[fd]))	// fd 越界 / 长度为负 / 该 fd 没打开
		return -EINVAL;
	if (!count)		// 读 0 字节直接返回
		return 0;
	verify_area(buf,count);	// 检查 buf 这段用户内存（必要时触发 COW 建页）
	inode = file->f_inode;
	if (inode->i_pipe)	// 读管道文件
		// if 是 "读端"（f_mode bit0）则 read_pipe，否则 -EIO（打开方向不对）
		return (file->f_mode&1)?read_pipe(inode,buf,count):-EIO;
	if (S_ISCHR(inode->i_mode))	// 读字符设备文件
		return rw_char(READ,inode->i_zone[0],buf,count,&file->f_pos);
	if (S_ISBLK(inode->i_mode))	// 读块设备文件
		return block_read(inode->i_zone[0],&file->f_pos,buf,count);
	if (S_ISDIR(inode->i_mode) || S_ISREG(inode->i_mode)) {	// 读普通文件或目录
		if (count+file->f_pos > inode->i_size)	// 如果会读过文件末尾，截断到文件末尾
			count = inode->i_size - file->f_pos;
		if (count<=0)							// 已在末尾或 count<=0，返回 0 字节
			return 0;
		return file_read(inode,file,buf,count);
	}
	// 其他类型（如未知类型）不支持读
	printk("(Read)inode->i_mode=%06o\n\r",inode->i_mode);
	return -EINVAL;
}

/*
 * sys_write(fd, buf, count)
 *
 * write 系统调用：把用户缓冲区 buf 的 count 字节写到 fd，返回实际写入字节数，
 * 失败返回负错误码。同样按 inode 类型分派：
 *   管道     → write_pipe（f_mode bit2 表示是写端，写端全关则 SIGPIPE）
 *   字符设备 → rw_char(WRITE,...)（tty 等）
 *   块设备   → block_write（按字节偏移写原始块）
 *   普通文件 → file_write（按块写入，必要时分配块、扩大 i_size）
 * 与 sys_read 不同，这里没有 verify_area（是读用户内存，不是写用户内存）。
 */
int sys_write(unsigned int fd,char * buf,int count)
{
	struct file * file;
	struct m_inode * inode;
	
	if (fd>=NR_OPEN || count <0 || !(file=current->filp[fd]))
		return -EINVAL;			// 参数非法/未打开
	if (!count)
		return 0;				// 写 0 字节
	inode=file->f_inode;
	if (inode->i_pipe)	// 写管道文件
		return (file->f_mode&2)?write_pipe(inode,buf,count):-EIO;
	if (S_ISCHR(inode->i_mode))	// 写字符设备文件
		return rw_char(WRITE,inode->i_zone[0],buf,count,&file->f_pos);
	if (S_ISBLK(inode->i_mode))	// 写块设备文件
		return block_write(inode->i_zone[0],&file->f_pos,buf,count);
	if (S_ISREG(inode->i_mode))	// 写普通文件
		return file_write(inode,file,buf,count);
	// 其他类型（如目录）不允许写
	printk("(Write)inode->i_mode=%06o\n\r",inode->i_mode);
	return -EINVAL;
}

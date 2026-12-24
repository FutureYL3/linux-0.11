/*
 *  linux/fs/open.c
 *
 *  (C) 1991  Linus Torvalds
 */

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <utime.h>
#include <sys/stat.h>

#include <linux/sched.h>
#include <linux/tty.h>
#include <linux/kernel.h>
#include <asm/segment.h>

int sys_ustat(int dev, struct ustat * ubuf)
{
	return -ENOSYS;
}

int sys_utime(char * filename, struct utimbuf * times)
{
	struct m_inode * inode;
	long actime,modtime;

	if (!(inode=namei(filename)))
		return -ENOENT;
	if (times) {
		actime = get_fs_long((unsigned long *) &times->actime);
		modtime = get_fs_long((unsigned long *) &times->modtime);
	} else
		actime = modtime = CURRENT_TIME;
	inode->i_atime = actime;
	inode->i_mtime = modtime;
	inode->i_dirt = 1;
	iput(inode);
	return 0;
}

/*
 * XXX should we use the real or effective uid?  BSD uses the real uid,
 * so as to make this call useful to setuid programs.
 */
int sys_access(const char * filename,int mode)
{
	struct m_inode * inode;
	int res, i_mode;

	mode &= 0007;
	if (!(inode=namei(filename)))
		return -EACCES;
	i_mode = res = inode->i_mode & 0777;
	iput(inode);
	if (current->uid == inode->i_uid)
		res >>= 6;
	else if (current->gid == inode->i_gid)
		res >>= 6;
	if ((res & 0007 & mode) == mode)
		return 0;
	/*
	 * XXX we are doing this test last because we really should be
	 * swapping the effective with the real user id (temporarily),
	 * and then calling suser() routine.  If we do call the
	 * suser() routine, it needs to be called last. 
	 */
	if ((!current->uid) &&
	    (!(mode & 1) || (i_mode & 0111)))
		return 0;
	return -EACCES;
}

int sys_chdir(const char * filename)
{
	struct m_inode * inode;

	if (!(inode = namei(filename)))
		return -ENOENT;
	if (!S_ISDIR(inode->i_mode)) {
		iput(inode);
		return -ENOTDIR;
	}
	iput(current->pwd);
	current->pwd = inode;
	return (0);
}

int sys_chroot(const char * filename)
{
	struct m_inode * inode;

	if (!(inode=namei(filename)))
		return -ENOENT;
	if (!S_ISDIR(inode->i_mode)) {
		iput(inode);
		return -ENOTDIR;
	}
	iput(current->root);
	current->root = inode;
	return (0);
}

int sys_chmod(const char * filename,int mode)
{
	struct m_inode * inode;

	if (!(inode=namei(filename)))
		return -ENOENT;
	if ((current->euid != inode->i_uid) && !suser()) {
		iput(inode);
		return -EACCES;
	}
	inode->i_mode = (mode & 07777) | (inode->i_mode & ~07777);
	inode->i_dirt = 1;
	iput(inode);
	return 0;
}

int sys_chown(const char * filename,int uid,int gid)
{
	struct m_inode * inode;

	if (!(inode=namei(filename)))
		return -ENOENT;
	if (!suser()) {
		iput(inode);
		return -EACCES;
	}
	inode->i_uid=uid;
	inode->i_gid=gid;
	inode->i_dirt=1;
	iput(inode);
	return 0;
}

/*
 * sys_open(filename, flag, mode)
 *
 * open 系统调用的实现：
 *   1. 在进程的文件描述符表 current->filp[] 里找一个最小的空闲 fd；
 *   2. 在全局 file_table[] 里找一个空闲的 struct file；
 *   3. 通过 open_namei() 解析路径，得到（或创建）目标文件 inode；
 *   4. 填好 struct file（f_mode/f_flags/f_inode/f_pos 等），把它绑定到 fd 上。
 * 成功返回 fd（0,1,2...）；失败返回负错误码（-EINVAL 无可用槽位，
 * 或 open_namei 返回的 -ENOENT/-EISDIR/-EACCES/-ENOSPC/-EEXIST/-EPERM 等）。
 *   flag: 打开方式（O_RDONLY/O_WRONLY/O_RDWR + O_CREAT/O_EXCL/O_TRUNC/O_APPEND...）
 *   mode: 新建文件时的权限位（如 0644），只在需要创建文件时有用
 */
int sys_open(const char * filename,int flag,int mode)
{
	struct m_inode * inode;
	struct file * f;
	int i,fd;

	// 先用 umask 过滤掉不允许的权限位（open_namei 里还会再 & 一次）
	mode &= 0777 & ~current->umask;		// 默认不给组用户和其他用户写权限
	// 在当前进程的文件描述符表里找最小的空闲位置：filp[fd]==NULL 表示未使用
	// （fd 0/1/2 分别是 stdin/stdout/stderr，通常已被占）
	for(fd=0 ; fd<NR_OPEN ; fd++)
		if (!current->filp[fd])
			break;
	if (fd>=NR_OPEN)	// 满了，返回 -EINVAL
		return -EINVAL;
	// 新打开的 fd 默认不带 close-on-exec 标记（execve 时不会被关闭），
	// 防止旧的 close_on_exec 位残留到新 fd 上
	current->close_on_exec &= ~(1<<fd);		// 确保新打开的 fd 默认不带 close-on-exec 标志
	// 在全局打开文件表 file_table[NR_FILE] 里找一个 f_count==0 的空闲项
	f=0+file_table;
	// 在全局文件打开表里找一个空槽（无引用计数）
	for (i=0 ; i<NR_FILE ; i++,f++)
		if (!f->f_count) break;
	if (i>=NR_FILE)
		return -EINVAL;	// 满了，返回 -EINVAL
	// 先把这个 file 结构绑定到 fd 上（filp[fd] = f），引用计数 +1
	(current->filp[fd]=f)->f_count++;	// 将 fd 绑定到 f，并将 f 的引用计数 +1
	// 真正解析路径：找到/创建目标 inode，成功则 inode 已引用，失败返回负错误码
	if ((i=open_namei(filename,flag,mode,&inode))<0) {
		// 失败：撤销刚才占用的 fd 和 file 槽位
		current->filp[fd]=NULL;
		f->f_count=0;
		return i;
	}
/* ttys are somewhat special (ttyxx major==4, tty major==5) */
	// 字符设备：tty 有些特殊处理（ttyxx 主设备号 4，tty 主设备号 5）
	if (S_ISCHR(inode->i_mode))
		// 主设备号 4：普通 tty 设备(tty0/tty1...)，设备号存在 i_zone[0] 里
		if (MAJOR(inode->i_zone[0])==4) {
			// 若当前进程是会话首进程且还没有控制 tty，则把这块 tty 设为它的控制终端
			if (current->leader && current->tty<0) {
				current->tty = MINOR(inode->i_zone[0]);		// 记下控制终端号
				tty_table[current->tty].pgrp = current->pgrp;	// 记录该 tty 的前台进程组
			}
		} else if (MAJOR(inode->i_zone[0])==5)
			// 主设备号 5：当前控制终端（/dev/tty），没有控制终端就不能打开
			if (current->tty<0) {
				iput(inode);			// 归还 inode 引用
				current->filp[fd]=NULL;	// 撤销 fd
				f->f_count=0;			// 撤销 file 槽位
				return -EPERM;
			}
/* Likewise with block-devices: check for floppy_change */
	// 块设备：检查软盘/块设备是否换了盘（cache 失效处理）
	if (S_ISBLK(inode->i_mode))
		check_disk_change(inode->i_zone[0]);
	// 填好 struct file 的各个字段
	f->f_mode = inode->i_mode;	// 0.11 里 f_mode 存的是 inode 的模式（文件类型+权限）
	f->f_flags = flag;			// 打开标志（O_RDONLY/O_WRONLY/O_RDWR/O_APPEND...）
	f->f_count = 1;				// 引用计数：当前进程持有
	f->f_inode = inode;			// 指向该文件的 inode
	f->f_pos = 0;				// 读写位置从 0 开始
	return (fd);
}

/* 以 O_CREAT | O_TRUNC 选项调用 sys_open() */
int sys_creat(const char * pathname, int mode)
{
	return sys_open(pathname, O_CREAT | O_TRUNC, mode);
}

int sys_close(unsigned int fd)
{	
	struct file * filp;

	if (fd >= NR_OPEN)
		return -EINVAL;
	current->close_on_exec &= ~(1<<fd);	// 将 fd 对应位图的位置为 0
	if (!(filp = current->filp[fd]))	// 文件指针不存在，返回 -EINVAL
		return -EINVAL;
	current->filp[fd] = NULL;			// fd 对应文件指针置为 NULL，表示 fd 未使用
	if (filp->f_count == 0)				// 关闭一个引用计数为 0 的文件，报错
		panic("Close: file count is 0");
	if (--filp->f_count)				// 如果关闭后还有别的引用，return 0 即可
		return (0);
	iput(filp->f_inode);			// 关闭后引用计数为 0，释放 inode
	return (0);
}

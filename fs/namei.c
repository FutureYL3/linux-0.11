/*
 *  linux/fs/namei.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * Some corrections by tytso.
 */

#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/segment.h>

#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <const.h>
#include <sys/stat.h>

#define ACC_MODE(x) ("\004\002\006\377"[(x)&O_ACCMODE])

/*
 * comment out this line if you want names > NAME_LEN chars to be
 * truncated. Else they will be disallowed.
 */
/* #define NO_TRUNCATE */

#define MAY_EXEC 1
#define MAY_WRITE 2
#define MAY_READ 4

/*
 *	permission()
 *
 * is used to check for read/write/execute permissions on a file.
 * I don't know if we should look at just the euid or both euid and
 * uid, but that should be easily changed.
 */
static int permission(struct m_inode * inode,int mask)
{
	int mode = inode->i_mode;

/* special case: not even root can read/write a deleted file */
	if (inode->i_dev && !inode->i_nlinks)
		return 0;
	else if (current->euid==inode->i_uid)
		mode >>= 6;
	else if (current->egid==inode->i_gid)
		mode >>= 3;
	if (((mode & mask & 0007) == mask) || suser())
		return 1;
	return 0;
}

/*
 * ok, we cannot use strncmp, as the name is not in our data space.
 * Thus we'll have to use match. No big problem. Match also makes
 * some sanity tests.
 *
 * NOTE! unlike strncmp, match returns 1 for success, 0 for failure.
 */
static int match(int len,const char * name,struct dir_entry * de)
{
	register int same __asm__("ax");

	if (!de || !de->inode || len > NAME_LEN)
		return 0;
	if (len < NAME_LEN && de->name[len])
		return 0;
	__asm__("cld\n\t"
		"fs ; repe ; cmpsb\n\t"
		"setz %%al"
		:"=a" (same)
		:"0" (0),"S" ((long) name),"D" ((long) de->name),"c" (len)
		:"cx","di","si");
	return same;
}

/*
 *	find_entry()
 *
 * finds an entry in the specified directory with the wanted name. It
 * returns the cache buffer in which the entry was found, and the entry
 * itself (as a parameter - res_dir). It does NOT read the inode of the
 * entry - you'll have to do that yourself if you want to.
 *
 * This also takes care of the few special cases due to '..'-traversal
 * over a pseudo-root and a mount point.
 *
 * 线性扫描 *dir 中名字为 name 的目录项，找到就返回它所在的目录块缓冲区
 * （调用者负责 brelse），并通过 res_dir 传出该项指针；找不到返回 NULL。
 * 本函数不读取目录项指向的 inode；'..' 会按伪根/挂载点做特殊处理。
 */
static struct buffer_head * find_entry(struct m_inode ** dir,
	const char * name, int namelen, struct dir_entry ** res_dir)
{
	int entries;
	int block,i;
	struct buffer_head * bh;
	struct dir_entry * de;
	struct super_block * sb;

	// 名字过长（超过 NAME_LEN=14）：
	//   NO_TRUNCATE 定义时直接判找不到；
	//   否则静默截断到 14 字节——这样对不同名字前 14 字节相同的情况会误匹配，
	//   是 0.11 为简单起见做的妥协
#ifdef NO_TRUNCATE
	if (namelen > NAME_LEN)
		return NULL;
#else
	if (namelen > NAME_LEN)
		namelen = NAME_LEN;
#endif
	// 目录项总数 = 目录文件大小(i_size，字节) / 每个 dir_entry 的大小(16 字节)。
	// 注意这个 entries 是按“处理 '..' 之前的 *dir”算出来的；后面若把 *dir 换成
	// 父文件系统的挂载点目录，entries 不会重算（实际目录开头的 '..' 总能扫到）
	entries = (*dir)->i_size / (sizeof (struct dir_entry));
	*res_dir = NULL;			// 输出参数先置空，表示还没找到
	if (!namelen)
		return NULL;			// 空名字非法
/* check for '..', as we might have to do some "magic" for it */
	// 特例处理 '..'：不能简单地按名字查找，还要考虑是否在伪根、是否在挂载点上
	if (namelen==2 && get_fs_byte(name)=='.' && get_fs_byte(name+1)=='.') {
/* '..' in a pseudo-root results in a faked '.' (just change namelen) */
		// 情况一：当前目录就是当前进程的根（chroot/伪根），'..' 仍指向自己，
		// 于是把要查找的名字从 ".." 改成 "."——每个目录都有 "." 这一项，
		// 它指向目录自身，正好就是伪根的父目录；match 会把 1 字节 "."
		// 与目录里的 "." 项匹配上（de->name[1] 为 0）
		if ((*dir) == current->root)
			namelen=1;
		else if ((*dir)->i_num == ROOT_INO) {
/* '..' over a mount-point results in 'dir' being exchanged for the mounted
   directory-inode. NOTE! We set mounted, so that we can iput the new dir */
			// 情况二：当前目录是某个文件系统的根 inode（i_num == ROOT_INO）
			// → 它的 '..' 应该跨回挂载点所在的那个目录，
			//   而这个挂载点目录的 inode 被记在它自己超级块的 s_imount 里
			sb=get_super((*dir)->i_dev);	// 取当前文件系统（被挂载的文件系统）的超级块
			if (sb->s_imount) {		//  s_imount 字段保存的是父文件系统里的挂载点目录 inode
				iput(*dir);			// 释放原来子文件系统根 inode 的引用
				(*dir)=sb->s_imount;	// 换成父文件系统里的挂载点目录 inode
				(*dir)->i_count++;	// 为新 inode 增加一个引用（iput/引用计数要配对）
			}
		}
	}
	// 目录文件至少要有第 0 个块，否则里面不可能有目录项
	if (!(block = (*dir)->i_zone[0]))
		return NULL;
	// 读出目录的第一个块，失败也返回 NULL
	if (!(bh = bread((*dir)->i_dev,block)))
		return NULL;
	// 线性扫描：de 指向块内当前目录项，i 是已扫描的项号（跨块累计）
	i = 0;
	de = (struct dir_entry *) bh->b_data;
	while (i < entries) {
		// de 已经越过本块末尾：换到下一块目录块。
		// 第 i 个目录项属于目录文件的第 i/64 块，用 bmap 查出它的磁盘块号
		if ((char *)de >= BLOCK_SIZE+bh->b_data) {
			brelse(bh);				// 先释放旧块
			bh = NULL;
			if (!(block = bmap(*dir,i/DIR_ENTRIES_PER_BLOCK)) ||
			    !(bh = bread((*dir)->i_dev,block))) {
				// 这一块要么不存在（bmap 返回 0）要么读失败：跳过整块的 64 个项
				i += DIR_ENTRIES_PER_BLOCK;
				continue;
			}
			de = (struct dir_entry *) bh->b_data;	// 从新块开头继续
		}
		// 命中：传出该项指针（调用者据此拿 de->inode），并把所在缓冲区返给调用者
		// （调用者负责 brelse 释放；这里不释放）
		if (match(namelen,name,de)) {
			*res_dir = de;
			return bh;
		}
		de++;					// 下一个目录项
		i++;
	}
	// 所有项都扫完没找到：释放最后一个块并返回 NULL
	brelse(bh);
	return NULL;
}

/*
 *	add_entry()
 *
 * adds a file entry to the specified directory, using the same
 * semantics as find_entry(). It returns NULL if it failed.
 *
 * NOTE!! The inode part of 'de' is left at 0 - which means you
 * may not sleep between calling this and putting something into
 * the entry, as someone else might have used it while you slept.
 *
 * 在目录 dir 里加入一个新目录项：找一个空闲项（inode 号为 0 的 dir_entry），
 * 写入名字，通过 res_dir 传出该项指针并返回它所在的目录块缓冲区（调用者
 * 负责 brelse 并填 inode 号）。没有空项时按需扩展目录文件（create_block）。
 * 失败返回 NULL。名字过长按 NO_TRUNCATE 决定拒绝或截断到 NAME_LEN。
 */
static struct buffer_head * add_entry(struct m_inode * dir,
	const char * name, int namelen, struct dir_entry ** res_dir)
{
	int block,i;
	struct buffer_head * bh;
	struct dir_entry * de;

	*res_dir = NULL;			// 输出参数先置空（没找到空闲项时保持 NULL）
	// 名字过长（> NAME_LEN=14）：NO_TRUNCATE 时直接失败，否则静默截断到 14 字节
#ifdef NO_TRUNCATE
	if (namelen > NAME_LEN)
		return NULL;
#else
	if (namelen > NAME_LEN)
		namelen = NAME_LEN;
#endif
	if (!namelen)
		return NULL;			// 空名字不能作为目录项
	// 目录文件必须有第 0 块；目录的目录项就存在它的数据块里
	if (!(block = dir->i_zone[0]))
		return NULL;
	if (!(bh = bread(dir->i_dev,block)))
		return NULL;
	i = 0;						// i = 已扫描过的目录项序号（跨块累计）
	de = (struct dir_entry *) bh->b_data;	// de = 当前目录项指针
	while (1) {
		// 越过本块末尾：换下一块。这里用 create_block（create=1）——目录空间
		// 不够时会分配新的目录块并把块号写进 inode 的 i_zone 索引结构；
		// 第 i 个目录项属于目录文件的第 i/64 块
		if ((char *)de >= BLOCK_SIZE+bh->b_data) {
			brelse(bh);
			bh = NULL;
			block = create_block(dir,i/DIR_ENTRIES_PER_BLOCK);
			if (!block)			// 分配失败/磁盘满
				return NULL;
			// 读出下一个块
			if (!(bh = bread(dir->i_dev,block))) {
				i += DIR_ENTRIES_PER_BLOCK;	// 读不到这一块，跳过整块
				continue;
			}
			de = (struct dir_entry *) bh->b_data;	// 从新块开头继续
		}
		// 这一项的位置超出了目录当前的 i_size：说明是第一次用到这块末尾，
		// 把 inode 号清 0（标记为空闲项），并把 i_size 扩到包含这一项
		if (i*sizeof(struct dir_entry) >= dir->i_size) {
			de->inode=0;
			dir->i_size = (i+1)*sizeof(struct dir_entry);
			dir->i_dirt = 1;	// 目录 inode 内容变了，需要写回
			dir->i_ctime = CURRENT_TIME;
		}
		// 找到空闲项（inode 号 0）：写入名字（不足 NAME_LEN 的字节补 0）。
		// 注意这里故意不写 inode 号，由调用者填（见上方 NOTE：中间不能睡眠）
		if (!de->inode) {
			dir->i_mtime = CURRENT_TIME;
			for (i=0; i < NAME_LEN ; i++)
				de->name[i]=(i<namelen)?get_fs_byte(name+i):0;
			bh->b_dirt = 1;		// 目录块被修改，置脏等待写回
			*res_dir = de;		// 传出这个空闲项给调用者
			return bh;			// 返回目录块缓冲区（调用者 brelse）
		}
		de++;					// 该项已被占用，看下一项
		i++;
	}
	brelse(bh);
	return NULL;
}

/*
 *	get_dir()
 *
 * Getdir traverses the pathname until it hits the topmost directory.
 * It returns NULL on failure.
 *
 * 沿路径逐级解析，返回“最后一级名字所在目录”的 inode；最后一段名字本身
 * 不解析，留给调用者（dir_namei/open_namei/namei）。失败返回 NULL。
 * 返回的 inode 已 i_count++，调用者用完要 iput。
 */
static struct m_inode * get_dir(const char * pathname)
{
	char c;
	const char * thisname;
	struct m_inode * inode;
	struct buffer_head * bh;
	int namelen,inr,idev;
	struct dir_entry * de;

	// 当前进程必须有根目录和自己的当前目录 inode，否则内核状态已坏
	if (!current->root || !current->root->i_count)
		panic("No root inode");
	if (!current->pwd || !current->pwd->i_count)
		panic("No cwd inode");
	// 决定起点：以 '/' 开头的绝对路径从根目录开始；否则从当前目录开始；
	// 空路径（第一个字节为 0）非法
	if ((c=get_fs_byte(pathname))=='/') {
		inode = current->root;
		pathname++;				// 跳过开头的 '/'
	} else if (c)
		inode = current->pwd;
	else
		return NULL;	/* empty name is bad */
	inode->i_count++;	// 取一份引用（返回前/出错时都要 iput 配对）
	while (1) {
		thisname = pathname;	// 本段名字的起点
		// 要进入这个目录，当前 inode 必须确实是目录，并且有“可搜索”权限
		// （目录的 x 位表示能否进入/在其中查找，不是执行文件的意思）
		if (!S_ISDIR(inode->i_mode) || !permission(inode,MAY_EXEC)) {
			iput(inode);
			return NULL;
		}
		// 扫描本段名字，直到遇到 '/' 或串尾（0）；namelen 记下本段长度，
		// pathname 则指向 '/' 的下一个字符（若到串尾则指向结尾的空字节）
		for(namelen=0;(c=get_fs_byte(pathname++))&&(c!='/');namelen++)
			/* nothing */ ;
		// 已经到串尾（没有 '/' 了）：这一段就是最后一级名字。
		// 不解析它，直接返回它所在目录的 inode，由调用者去查最后这一项
		if (!c)
			return inode;
		// 后面还有 '/'：在当前目录里查 thisname 这一段的目录项
		if (!(bh = find_entry(&inode,thisname,namelen,&de))) {
			iput(inode);
			return NULL;
		}
		inr = de->inode;		// 目录项里存的下一级 inode 号
		idev = inode->i_dev;	// 下一级在同一设备上
		brelse(bh);				// 释放目录块缓冲区
		iput(inode);			// 释放当前目录 inode 的引用
		if (!(inode = iget(idev,inr)))	// 取下一级 inode（从缓存或读盘），开始下一轮
			return NULL;
	}
}

/*
 *	dir_namei()
 *
 * dir_namei() returns the inode of the directory of the
 * specified name, and the name within that directory.
 */
static struct m_inode * dir_namei(const char * pathname,
	int * namelen, const char ** name)
{
	char c;
	const char * basename;
	struct m_inode * dir;

	if (!(dir = get_dir(pathname)))
		return NULL;
	basename = pathname;
	while (c=get_fs_byte(pathname++))
		if (c=='/')
			basename=pathname;
	*namelen = pathname-basename-1;
	*name = basename;
	return dir;
}

/*
 *	namei()
 *
 * is used by most simple commands to get the inode of a specified name.
 * Open, link etc use their own routines, but this is enough for things
 * like 'chmod' etc.
 */

/*
 * 通过路径名（用户态字符串）解析出目标文件的内存 inode。
 * 成功返回 m_inode（i_count 已加 1，调用者用完须 iput），失败返回 NULL。
 * 供 chmod/chown/stat/chdir/sys_mount 等“只查 inode”的场景使用；
 * open 用的是 open_namei()，会额外处理 O_CREAT/O_TRUNC 等。
 */
struct m_inode * namei(const char * pathname)
{
	const char * basename;
	int inr,dev,namelen;
	struct m_inode * dir;
	struct buffer_head * bh;
	struct dir_entry * de;

	// 解析到最后一个目录，得到父目录 inode dir，
	// 并通过 namelen/basename 返回路径最后一段的名字
	if (!(dir = dir_namei(pathname,&namelen,&basename)))
		return NULL;
	// 路径以 '/' 结尾（如 "/usr/"、"/"）：最后一段为空，
	// dir 本身就是目标，直接返回
	if (!namelen)			/* special case: '/usr/' etc */
		return dir;
	// 在父目录里查找最后一段名字对应的目录项（内部逐项用 match() 比较）
	bh = find_entry(&dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);		// 没找到：归还父目录引用
		return NULL;
	}
	inr = de->inode;		// 目录项里记录的 inode 号
	dev = dir->i_dev;		// 目标 inode 所在设备
	brelse(bh);			// 归还目录数据块的 buffer 引用
	iput(dir);			// 归还父目录 inode 引用
	// 按 (dev, inr) 取得目标 inode（命中缓存或读盘；若为挂载点会重定向）
	dir=iget(dev,inr);
	if (dir) {
		dir->i_atime=CURRENT_TIME;	// 更新访问时间
		dir->i_dirt=1;			// 标记需写回
	}
	return dir;
}

/*
 *	open_namei()
 *
 * namei for open - this is in fact almost the whole open-routine.
 *
 * 按 pathname 找到（或创建）目标文件，成功时把它的 m_inode 通过 res_inode 传出，
 * 返回 0；失败返回负的错误码（-ENOENT/-EISDIR/-EACCES/-ENOSPC/-EEXIST/-EPERM）。
 * 调用者（sys_open）负责最终 iput 这个 inode。
 *   flag: 打开方式（O_RDONLY/O_WRONLY/O_RDWR、O_CREAT、O_EXCL、O_TRUNC...）
 *   mode: 新建文件时的权限（不含文件类型，已由调用者/这里处理）
 */
int open_namei(const char * pathname, int flag, int mode,
	struct m_inode ** res_inode)
{
	const char * basename;
	int inr,dev,namelen;
	struct m_inode * dir, * inode;
	struct buffer_head * bh;
	struct dir_entry * de;

	// 规范化 flag：要截断(O_TRUNC)却只读(O_RDONLY，即访问模式 0)时，
	// 截断需要写权限，所以强行改成只写
	if ((flag & O_TRUNC) && !(flag & O_ACCMODE))	// flag 是打开文件后截断且只读
		flag |= O_WRONLY;							// 把只读改成只写（截断需要写权限）
	// 权限位去掉文件类型位，再屏蔽掉当前进程 umask 中的位（如 0022 → 去掉组/其他写）
	mode &= 0777 & ~current->umask;					// 默认不给组用户和其他用户写权限
	mode |= I_REGULAR;	// 把 mode 的高位（文件类型那几位）设成“普通文件”，使其成为完整的 i_mode
	// 解析路径：拿到“最后一级名字”所在目录的 inode(dir)、该名字(basename)及长度(namelen)
	if (!(dir = dir_namei(pathname,&namelen,&basename)))
		return -ENOENT;
	// namelen == 0：路径以 '/' 结尾（如 "/usr/"），说明最后一级就是目录本身
	if (!namelen) {			/* special case: '/usr/' etc */
		// 只有“只读打开”且不带 O_CREAT/O_TRUNC 才允许把目录当文件打开
		// （访问模式 O_RDONLY=0，所以用 & 0 判断；带了写/创建/截断就拒绝）
		if (!(flag & (O_ACCMODE|O_CREAT|O_TRUNC))) {	// 打开目录，如果不创建、不截断且只读，则返回这个目录本身的 inode
			*res_inode=dir;
			return 0;
		}
		iput(dir);
		return -EISDIR;	// 不能以写/创建/截断方式打开目录
	}
	// 在父目录里查找 basename 这个目录项：成功返回目录块 bh，并通过 de 传出该项
	// 在目录里找相应要打开的文件的
	bh = find_entry(&dir,basename,namelen,&de);
	// 目录里没有这一项
	if (!bh) {
		// 没带 O_CREAT → 文件不存在，失败
		if (!(flag & O_CREAT)) {	// 不是要创建文件，则直接返回 -ENOENT
			iput(dir);
			return -ENOENT;
		}
		// 要创建新文件：需要对父目录有写权限（在目录里增加一个目录项）
		if (!permission(dir,MAY_WRITE)) {	// 要创建的话，但对目录没有写权限
			iput(dir);
			return -EACCES;
		}
		// 分配一个新的 inode（位图找空位）并填基本字段
		// 新建一个 inode
		inode = new_inode(dir->i_dev);
		if (!inode) {
			iput(dir);
			return -ENOSPC;		// 没有空 inode 了
		}
		inode->i_uid = current->euid;	// 属主 = 当前进程有效 uid
		inode->i_mode = mode;			// 文件类型（普通文件）+ 权限
		inode->i_dirt = 1;				// inode 需要写回
		// 在目录里找一个空闲目录项并写入文件名（不写 inode 号）
		// 向目录里添加这个文件
		bh = add_entry(dir,basename,namelen,&de);
		if (!bh) {
			// 加不进去（目录满/磁盘满）：撤销刚建的 inode 和引用
			inode->i_nlinks--;
			iput(inode);
			iput(dir);
			return -ENOSPC;
		}
		// 把新 inode 号填进目录项，置脏并释放缓冲区引用
		de->inode = inode->i_num;
		bh->b_dirt = 1;
		brelse(bh);
		iput(dir);		// 父目录用完，归还引用
		*res_inode = inode;
		return 0;
	}
	// 找到了已存在的目录项：取出它的 inode 号与所在设备
	inr = de->inode;
	dev = dir->i_dev;
	brelse(bh);				// 释放目录块
	iput(dir);			// 释放父目录 inode
	// O_EXCL 与 O_CREAT 同用表示“文件必须不存在”，这里已存在 → 报错
	if (flag & O_EXCL)
		return -EEXIST;
	// 按 (dev, inr) 取得目标的 inode（可能从缓存，也可能读盘）
	if (!(inode=iget(dev,inr)))
		return -EACCES;
	// 权限检查：
	//   1) 若目标是目录且访问模式不是 O_RDONLY（即 O_WRONLY/O_RDWR，O_ACCMODE 非 0）→ 拒绝
	//      （O_RDONLY 时 O_ACCMODE 为 0，条件不成立，允许只读打开目录）
	//   2) 或者当前进程对文件没有与 flag 对应的权限（ACC_MODE 把 flag 转成 MAY_READ/MAY_WRITE）→ 拒绝
	if ((S_ISDIR(inode->i_mode) && (flag & O_ACCMODE)) ||
	    !permission(inode,ACC_MODE(flag))) {
		iput(inode);
		return -EPERM;
	}
	inode->i_atime = CURRENT_TIME;	// 打开即访问，更新访问时间
	if (flag & O_TRUNC)				// 需要截断（前面已确保带写权限）
		truncate(inode);			// 把文件大小截为 0、释放原有数据块
	*res_inode = inode;
	return 0;
}

int sys_mknod(const char * filename, int mode, int dev)
{
	const char * basename;
	int namelen;
	struct m_inode * dir, * inode;
	struct buffer_head * bh;
	struct dir_entry * de;
	
	if (!suser())
		return -EPERM;
	if (!(dir = dir_namei(filename,&namelen,&basename)))
		return -ENOENT;
	if (!namelen) {
		iput(dir);
		return -ENOENT;
	}
	if (!permission(dir,MAY_WRITE)) {
		iput(dir);
		return -EPERM;
	}
	bh = find_entry(&dir,basename,namelen,&de);
	if (bh) {
		brelse(bh);
		iput(dir);
		return -EEXIST;
	}
	inode = new_inode(dir->i_dev);
	if (!inode) {
		iput(dir);
		return -ENOSPC;
	}
	inode->i_mode = mode;
	if (S_ISBLK(mode) || S_ISCHR(mode))
		inode->i_zone[0] = dev;
	inode->i_mtime = inode->i_atime = CURRENT_TIME;
	inode->i_dirt = 1;
	bh = add_entry(dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);
		inode->i_nlinks=0;
		iput(inode);
		return -ENOSPC;
	}
	de->inode = inode->i_num;
	bh->b_dirt = 1;
	iput(dir);
	iput(inode);
	brelse(bh);
	return 0;
}

int sys_mkdir(const char * pathname, int mode)
{
	const char * basename;
	int namelen;
	struct m_inode * dir, * inode;
	struct buffer_head * bh, *dir_block;
	struct dir_entry * de;

	if (!suser())
		return -EPERM;
	if (!(dir = dir_namei(pathname,&namelen,&basename)))
		return -ENOENT;
	if (!namelen) {
		iput(dir);
		return -ENOENT;
	}
	if (!permission(dir,MAY_WRITE)) {
		iput(dir);
		return -EPERM;
	}
	bh = find_entry(&dir,basename,namelen,&de);
	if (bh) {
		brelse(bh);
		iput(dir);
		return -EEXIST;
	}
	inode = new_inode(dir->i_dev);
	if (!inode) {
		iput(dir);
		return -ENOSPC;
	}
	inode->i_size = 32;
	inode->i_dirt = 1;
	inode->i_mtime = inode->i_atime = CURRENT_TIME;
	if (!(inode->i_zone[0]=new_block(inode->i_dev))) {
		iput(dir);
		inode->i_nlinks--;
		iput(inode);
		return -ENOSPC;
	}
	inode->i_dirt = 1;
	if (!(dir_block=bread(inode->i_dev,inode->i_zone[0]))) {
		iput(dir);
		free_block(inode->i_dev,inode->i_zone[0]);
		inode->i_nlinks--;
		iput(inode);
		return -ERROR;
	}
	de = (struct dir_entry *) dir_block->b_data;
	de->inode=inode->i_num;
	strcpy(de->name,".");
	de++;
	de->inode = dir->i_num;
	strcpy(de->name,"..");
	inode->i_nlinks = 2;
	dir_block->b_dirt = 1;
	brelse(dir_block);
	inode->i_mode = I_DIRECTORY | (mode & 0777 & ~current->umask);
	inode->i_dirt = 1;
	bh = add_entry(dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);
		free_block(inode->i_dev,inode->i_zone[0]);
		inode->i_nlinks=0;
		iput(inode);
		return -ENOSPC;
	}
	de->inode = inode->i_num;
	bh->b_dirt = 1;
	dir->i_nlinks++;
	dir->i_dirt = 1;
	iput(dir);
	iput(inode);
	brelse(bh);
	return 0;
}

/*
 * routine to check that the specified directory is empty (for rmdir)
 */
static int empty_dir(struct m_inode * inode)
{
	int nr,block;
	int len;
	struct buffer_head * bh;
	struct dir_entry * de;

	len = inode->i_size / sizeof (struct dir_entry);
	if (len<2 || !inode->i_zone[0] ||
	    !(bh=bread(inode->i_dev,inode->i_zone[0]))) {
	    	printk("warning - bad directory on dev %04x\n",inode->i_dev);
		return 0;
	}
	de = (struct dir_entry *) bh->b_data;
	if (de[0].inode != inode->i_num || !de[1].inode || 
	    strcmp(".",de[0].name) || strcmp("..",de[1].name)) {
	    	printk("warning - bad directory on dev %04x\n",inode->i_dev);
		return 0;
	}
	nr = 2;
	de += 2;
	while (nr<len) {
		if ((void *) de >= (void *) (bh->b_data+BLOCK_SIZE)) {
			brelse(bh);
			block=bmap(inode,nr/DIR_ENTRIES_PER_BLOCK);
			if (!block) {
				nr += DIR_ENTRIES_PER_BLOCK;
				continue;
			}
			if (!(bh=bread(inode->i_dev,block)))
				return 0;
			de = (struct dir_entry *) bh->b_data;
		}
		if (de->inode) {
			brelse(bh);
			return 0;
		}
		de++;
		nr++;
	}
	brelse(bh);
	return 1;
}

int sys_rmdir(const char * name)
{
	const char * basename;
	int namelen;
	struct m_inode * dir, * inode;
	struct buffer_head * bh;
	struct dir_entry * de;

	if (!suser())
		return -EPERM;
	if (!(dir = dir_namei(name,&namelen,&basename)))
		return -ENOENT;
	if (!namelen) {
		iput(dir);
		return -ENOENT;
	}
	if (!permission(dir,MAY_WRITE)) {
		iput(dir);
		return -EPERM;
	}
	bh = find_entry(&dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);
		return -ENOENT;
	}
	if (!(inode = iget(dir->i_dev, de->inode))) {
		iput(dir);
		brelse(bh);
		return -EPERM;
	}
	if ((dir->i_mode & S_ISVTX) && current->euid &&
	    inode->i_uid != current->euid) {
		iput(dir);
		iput(inode);
		brelse(bh);
		return -EPERM;
	}
	if (inode->i_dev != dir->i_dev || inode->i_count>1) {
		iput(dir);
		iput(inode);
		brelse(bh);
		return -EPERM;
	}
	if (inode == dir) {	/* we may not delete ".", but "../dir" is ok */
		iput(inode);
		iput(dir);
		brelse(bh);
		return -EPERM;
	}
	if (!S_ISDIR(inode->i_mode)) {
		iput(inode);
		iput(dir);
		brelse(bh);
		return -ENOTDIR;
	}
	if (!empty_dir(inode)) {
		iput(inode);
		iput(dir);
		brelse(bh);
		return -ENOTEMPTY;
	}
	if (inode->i_nlinks != 2)
		printk("empty directory has nlink!=2 (%d)",inode->i_nlinks);
	de->inode = 0;
	bh->b_dirt = 1;
	brelse(bh);
	inode->i_nlinks=0;
	inode->i_dirt=1;
	dir->i_nlinks--;
	dir->i_ctime = dir->i_mtime = CURRENT_TIME;
	dir->i_dirt=1;
	iput(dir);
	iput(inode);
	return 0;
}

/*
 * sys_unlink(name)
 *
 * unlink 系统调用：删除目录项 name（删除一个文件名/硬链接）。成功返回 0，
 * 失败返回负错误码。删除只是把目录项里的 inode 号清 0（释放该名字），
 * 并让目标 inode 的 i_nlinks 减一；只有当 i_nlinks 减到 0 时，该 inode
 * （及其数据块）才会在随后的 iput 中被真正释放。若还有别的硬链接指向它，
 * 文件数据仍然存在。目录不能用 unlink 删（要用 rmdir）。
 */
int sys_unlink(const char * name)
{
	const char * basename;
	int namelen;
	struct m_inode * dir, * inode;
	struct buffer_head * bh;
	struct dir_entry * de;

	// 解析路径：得到最后一级名字所在目录 dir 及该名字 basename/namelen
	if (!(dir = dir_namei(name,&namelen,&basename)))
		return -ENOENT;
	// 路径以 '/' 结尾（指向目录本身）或名字为空 → 不能删
	if (!namelen) {
		iput(dir);
		return -ENOENT;
	}
	// 删除目录项需要对父目录有写权限
	if (!permission(dir,MAY_WRITE)) {
		iput(dir);
		return -EPERM;
	}
	// 在目录里找到这个目录项（返回其所在块 bh，de 指向该项）
	bh = find_entry(&dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);
		return -ENOENT;			// 文件不存在
	}
	// 按目录项里的 inode 号取出目标 inode（读进内存）
	if (!(inode = iget(dir->i_dev, de->inode))) {
		iput(dir);
		brelse(bh);
		return -ENOENT;
	}
	// 若父目录带粘滞位(S_ISVTX)：非 root 只能删除自己拥有的文件，
	// 或父目录归自己所有（防止在公共目录 /tmp 里删别人的文件）
	if ((dir->i_mode & S_ISVTX) && !suser() &&
	    current->euid != inode->i_uid &&
	    current->euid != dir->i_uid) {
		iput(dir);
		iput(inode);
		brelse(bh);
		return -EPERM;
	}
	// 目标是目录：unlink 不能删目录，要用 rmdir
	if (S_ISDIR(inode->i_mode)) {
		iput(inode);
		iput(dir);
		brelse(bh);
		return -EPERM;
	}
	// 链接数已经是 0（异常状态）：打印告警并把它修正为 1，避免减成负数
	if (!inode->i_nlinks) {
		printk("Deleting nonexistent file (%04x:%d), %d\n",
			inode->i_dev,inode->i_num,inode->i_nlinks);
		inode->i_nlinks=1;
	}
	// 把目录项里的 inode 号清 0（该项变为空闲），目录块置脏
	de->inode = 0;
	bh->b_dirt = 1;
	brelse(bh);
	// 目标 inode 的链接数减一，更新状态时间和修改时间；置脏等写回
	inode->i_nlinks--;
	inode->i_dirt = 1;
	inode->i_ctime = CURRENT_TIME;
	iput(inode);		// 归还引用；若 nlinks 已为 0，iput 会释放 inode 及其数据块
	iput(dir);
	return 0;
}

/*
 * sys_link(oldname, newname)
 *
 * link 系统调用：为已存在的文件 oldname 创建一个新的硬链接 newname。
 * 即在 newname 所在目录里添加一个目录项，指向 oldname 的同一个 inode，
 * 并把该 inode 的 i_nlinks 加一。成功返回 0，失败返回负错误码。
 * 限制：不能对目录建硬链接；两个名字必须在同一设备（同一文件系统）上
 * （不能跨设备）；newname 不能已存在；需要对 newname 所在目录有写权限。
 */
int sys_link(const char * oldname, const char * newname)
{
	struct dir_entry * de;
	struct m_inode * oldinode, * dir;
	struct buffer_head * bh;
	const char * basename;
	int namelen;

	// 先找到 oldname 对应的 inode（必须已存在）
	oldinode=namei(oldname);
	if (!oldinode)
		return -ENOENT;
	// 不能给目录建硬链接（否则会破坏目录树的树形结构）
	if (S_ISDIR(oldinode->i_mode)) {
		iput(oldinode);
		return -EPERM;
	}
	// 解析 newname：得到它所在目录 dir 及最后一级名字 basename
	dir = dir_namei(newname,&namelen,&basename);
	if (!dir) {
		iput(oldinode);
		return -EACCES;
	}
	// newname 为空（以 '/' 结尾）→ 不能作为新链接名
	if (!namelen) {
		iput(oldinode);
		iput(dir);
		return -EPERM;
	}
	// 硬链接不能跨文件系统：两个 inode 必须属于同一设备
	if (dir->i_dev != oldinode->i_dev) {
		iput(dir);
		iput(oldinode);
		return -EXDEV;
	}
	// 在目标目录里新建目录项需要对目录有写权限
	if (!permission(dir,MAY_WRITE)) {
		iput(dir);
		iput(oldinode);
		return -EACCES;
	}
	// newname 已经存在 → 失败
	bh = find_entry(&dir,basename,namelen,&de);
	if (bh) {
		brelse(bh);
		iput(dir);
		iput(oldinode);
		return -EEXIST;
	}
	// 在目录里分配一个空闲目录项并写入名字
	bh = add_entry(dir,basename,namelen,&de);
	if (!bh) {
		iput(dir);
		iput(oldinode);
		return -ENOSPC;
	}
	// 把新目录项的 inode 号填成 oldname 的 inode 号 → 两个名字指向同一 inode
	de->inode = oldinode->i_num;
	bh->b_dirt = 1;
	brelse(bh);
	iput(dir);
	// 那个 inode 多了一个链接：nlinks++，更新状态时间/修改时间并置脏
	oldinode->i_nlinks++;
	oldinode->i_ctime = CURRENT_TIME;
	oldinode->i_dirt = 1;
	iput(oldinode);
	return 0;
}

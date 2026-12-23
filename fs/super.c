/*
 *  linux/fs/super.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * super.c contains code to handle the super-block tables.
 */
#include <linux/config.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <asm/system.h>

#include <errno.h>
#include <sys/stat.h>

int sync_dev(int dev);
void wait_for_keypress(void);

/* set_bit uses setb, as gas doesn't recognize setc */
#define set_bit(bitnr,addr) ({ \
register int __res __asm__("ax"); \
__asm__("bt %2,%3;setb %%al":"=a" (__res):"a" (0),"r" (bitnr),"m" (*(addr))); \
__res; })

struct super_block super_block[NR_SUPER];
/* this is initialized in init/main.c */
int ROOT_DEV = 0;

static void lock_super(struct super_block * sb)
{
	cli();
	while (sb->s_lock)
		sleep_on(&(sb->s_wait));
	sb->s_lock = 1;
	sti();
}

static void free_super(struct super_block * sb)
{
	cli();
	sb->s_lock = 0;
	wake_up(&(sb->s_wait));
	sti();
}

static void wait_on_super(struct super_block * sb)
{
	cli();
	while (sb->s_lock)
		sleep_on(&(sb->s_wait));
	sti();
}
/* 
 * “最初硬盘上的文件系统信息不是 Linux 0.11 内核写入的，
 * 而是系统安装/制作阶段在宿主机上运行的 mkfs（配合分区工具和文件拷贝）写入的；
 * 内核只认这个格式并在此基础上读写 
 */

/* 从内存里的超级块数组里找对应 dev 的超级块，没找到返回 NULL */
struct super_block * get_super(int dev)
{
	struct super_block * s;

	if (!dev)
		return NULL;
	s = 0+super_block;
	while (s < NR_SUPER+super_block)
		if (s->s_dev == dev) {
			wait_on_super(s);
			if (s->s_dev == dev)
				return s;
			s = 0+super_block;
		} else
			s++;
	return NULL;
}

void put_super(int dev)
{
	struct super_block * sb;
	struct m_inode * inode;
	int i;

	if (dev == ROOT_DEV) {
		printk("root diskette changed: prepare for armageddon\n\r");
		return;
	}
	if (!(sb = get_super(dev)))
		return;
	if (sb->s_imount) {
		printk("Mounted disk changed - tssk, tssk\n\r");
		return;
	}
	lock_super(sb);
	sb->s_dev = 0;
	for(i=0;i<I_MAP_SLOTS;i++)
		brelse(sb->s_imap[i]);
	for(i=0;i<Z_MAP_SLOTS;i++)
		brelse(sb->s_zmap[i]);
	free_super(sb);
	return;
}

static struct super_block * read_super(int dev)
{
	struct super_block * s;
	struct buffer_head * bh;
	int i,block;

	if (!dev)
		return NULL;
	/* 若设备是软盘且已换盘，先作废旧盘缓存；
     * 之后读取的超级块/位图才保证来自当前盘片 */
	check_disk_change(dev);
	// 尝试从内存里的超级块数组里读超级块
	if (s = get_super(dev))
		return s;	// 读到了，直接返回
	// 找内存里超级块数组的空闲槽位
	for (s = 0+super_block ;; s++) {
		// 全满了，返回 NULL
		if (s >= NR_SUPER+super_block)
			return NULL;
		if (!s->s_dev)
			break;
	}
	// 找到了槽位，先初始化
	s->s_dev = dev;		// 这个槽位的超级块属于设备 dev
	s->s_isup = NULL;
	s->s_imount = NULL;
	s->s_time = 0;
	s->s_rd_only = 0;
	s->s_dirt = 0;
	// 给这个块上锁，准备读
	lock_super(s);
	// 读设备 dev 上的超级块
	if (!(bh = bread(dev,1))) {
		s->s_dev=0;
		free_super(s);
		return NULL;
	}
	// 填充超级块的内容
	*((struct d_super_block *) s) =
		*((struct d_super_block *) bh->b_data);
	brelse(bh);		// 该块引用计数 -1
	// 不是 Minix 文件系统
	if (s->s_magic != SUPER_MAGIC) {
		s->s_dev = 0;
		free_super(s);
		return NULL;
	}
	// 初始化 inode 位图和数据块位图对应的块的缓存
	for (i=0;i<I_MAP_SLOTS;i++)
		s->s_imap[i] = NULL;
	for (i=0;i<Z_MAP_SLOTS;i++)
		s->s_zmap[i] = NULL;
	block=2;	// 块 0 是引导块、块 1 是超级块
	// 读取磁盘上的 inode 位图块，填充到缓存里
	for (i=0 ; i < s->s_imap_blocks ; i++)
		if (s->s_imap[i]=bread(dev,block))
			block++;
		else
			break;
	// 同理，这次是数据块位图块
	for (i=0 ; i < s->s_zmap_blocks ; i++)
		if (s->s_zmap[i]=bread(dev,block))
			block++;
		else
			break;
	// 所有的 inode 位图块和数据块位图块没读全，释放引用计数，释放 super，返回 NULL
	if (block != 2+s->s_imap_blocks+s->s_zmap_blocks) {
		for(i=0;i<I_MAP_SLOTS;i++)
			brelse(s->s_imap[i]);
		for(i=0;i<Z_MAP_SLOTS;i++)
			brelse(s->s_zmap[i]);
		s->s_dev=0;
		free_super(s);
		return NULL;
	}
	s->s_imap[0]->b_data[0] |= 1;	// inode 计数从 1 开始
	s->s_zmap[0]->b_data[0] |= 1;	// 同上
	free_super(s);	// 释放锁
	return s;
}

int sys_umount(char * dev_name)
{
	struct m_inode * inode;
	struct super_block * sb;
	int dev;

	if (!(inode=namei(dev_name)))
		return -ENOENT;
	dev = inode->i_zone[0];
	if (!S_ISBLK(inode->i_mode)) {
		iput(inode);
		return -ENOTBLK;
	}
	iput(inode);
	if (dev==ROOT_DEV)
		return -EBUSY;
	if (!(sb=get_super(dev)) || !(sb->s_imount))
		return -ENOENT;
	if (!sb->s_imount->i_mount)
		printk("Mounted inode has i_mount=0\n");
	for (inode=inode_table+0 ; inode<inode_table+NR_INODE ; inode++)
		if (inode->i_dev==dev && inode->i_count)
				return -EBUSY;
	sb->s_imount->i_mount=0;
	iput(sb->s_imount);
	sb->s_imount = NULL;
	iput(sb->s_isup);
	sb->s_isup = NULL;
	put_super(dev);
	sync_dev(dev);
	return 0;
}

/*
 * mount(dev_name, dir_name, rw_flag) 系统调用的实现：
 * 把块设备 dev_name 上的文件系统挂载到现有文件系统的目录 dir_name 上。
 * 根文件系统由 mount_root() 挂载，不经过本函数。
 * 注意：rw_flag 未使用，0.11 只支持读写挂载。
 */
int sys_mount(char * dev_name, char * dir_name, int rw_flag)
{
	struct m_inode * dev_i, * dir_i;
	struct super_block * sb;
	int dev;

	// 解析块设备文件路径（比如 /sda/xxx），取得对应 inode
	if (!(dev_i=namei(dev_name)))
		return -ENOENT;		// 块设备文件路径不存在
	dev = dev_i->i_zone[0];		// 块设备文件用 i_zone[0] 存设备号
	if (!S_ISBLK(dev_i->i_mode)) {	// 必须是块设备文件
		iput(dev_i);
		return -EPERM;
	}
	iput(dev_i);			// 只需设备号，归还设备节点 inode 引用
	// 解析挂载点目录路径
	if (!(dir_i=namei(dir_name)))
		return -ENOENT;		// 挂载点不存在
	// i_count != 1：除 namei 返回的引用外还有别的引用（如被作为 cwd/root），拒绝；
	// i_num == ROOT_INO：每个文件系统的 1 号 inode 都是其根目录，
	//   因此不许挂到任何文件系统的根上（"/" 或已有挂载点经 iget 重定向后也是根 inode），
	//   也就是不许遮盖/叠加到另一个文件系统上
	if (dir_i->i_count != 1 || dir_i->i_num == ROOT_INO) {
		iput(dir_i);
		return -EBUSY;
	}
	if (!S_ISDIR(dir_i->i_mode)) {	// 挂载点必须是目录
		iput(dir_i);
		return -EPERM;
	}
	// 读取（或取已缓存的）该设备的超级块（校验 MINIX 魔数、读入位图等）
	if (!(sb=read_super(dev))) {
		iput(dir_i);
		return -EBUSY;
	}
	// 该文件系统已经挂载过（同一设备不能重复挂载）
	if (sb->s_imount) {
		iput(dir_i);
		return -EBUSY;
	}
	// 该目录已经是一个挂载点（不允许在挂载点上再叠挂）
	if (dir_i->i_mount) {
		iput(dir_i);
		return -EPERM;
	}
	// 建立挂载关联：超级块记录挂载点 inode，挂载点 inode 打上 i_mount 标记
	// 之后 iget() 遇到 i_mount 的 inode 会重定向到被挂载文件系统的根 inode。
	// 这里不 iput(dir_i)：namei 返回的引用转交给 sb->s_imount 长期持有，
	// 直到 sys_umount() 才 iput(sb->s_imount) 释放
	sb->s_imount=dir_i;
	dir_i->i_mount=1;
	dir_i->i_dirt=1;		/* NOTE! we don't iput(dir_i) */
	return 0;			/* we do that in umount */
}

/* 
 * 在启动阶段把根设备（ROOT_DEV）上的文件系统挂载为整个系统的根目录，
 * 并让任务 1 的 root/pwd 指向它
 */
void mount_root(void)
{
	int i,free;
	struct super_block * p;
	struct m_inode * mi;

	// 检查 inode 大小
	if (32 != sizeof (struct d_inode))
		panic("bad i-node size");
	// 初始化全局文件表
	for(i=0;i<NR_FILE;i++)
		file_table[i].f_count=0;
	// 如果根设备是软盘，提示插入
	if (MAJOR(ROOT_DEV) == 2) {
		printk("Insert root floppy and press ENTER");
		wait_for_keypress();
	}
	// 初始化超级块数组
	for(p = &super_block[0] ; p < &super_block[NR_SUPER] ; p++) {
		p->s_dev = 0;
		p->s_lock = 0;
		p->s_wait = NULL;
	}
	// 读取根设备上的超级块（块 1）
	if (!(p=read_super(ROOT_DEV)))
		panic("Unable to mount root");
	// 读取根设备上的根 inode
	if (!(mi=iget(ROOT_DEV,ROOT_INO)))
		panic("Unable to read root i-node");
	mi->i_count += 3 ;	/* NOTE! it is logically used 4 times, not 1 */
	p->s_isup = p->s_imount = mi;	// 这个超级块记录这个 inode 为本文件系统的根 inode 和挂载点 inode
	current->pwd = mi;				// 当前进程的当前工作目录
	current->root = mi;				// 当前进程的根目录
	free=0;
	i=p->s_nzones;
	// 统计空闲的数据块数
	while (-- i >= 0)
		if (!set_bit(i&8191,p->s_zmap[i>>13]->b_data))
			free++;
	printk("%d/%d free blocks\n\r",free,p->s_nzones);
	free=0;
	i=p->s_ninodes+1;
	// 统计空闲的 inode 数
	while (-- i >= 0)
		if (!set_bit(i&8191,p->s_imap[i>>13]->b_data))
			free++;
	printk("%d/%d free inodes\n\r",free,p->s_ninodes);
}

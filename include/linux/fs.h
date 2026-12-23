/*
 * This file has definitions for some important file table
 * structures etc.
 */

#ifndef _FS_H
#define _FS_H

#include <sys/types.h>

/* devices are as follows: (same as minix, so we can use the minix
 * file system. These are major numbers.)
 *
 * 0 - unused (nodev)
 * 1 - /dev/mem
 * 2 - /dev/fd
 * 3 - /dev/hd
 * 4 - /dev/ttyx
 * 5 - /dev/tty
 * 6 - /dev/lp
 * 7 - unnamed pipes
 */

#define IS_SEEKABLE(x) ((x)>=1 && (x)<=3)

#define READ 0
#define WRITE 1
#define READA 2		/* read-ahead - don't pause */
#define WRITEA 3	/* "write-ahead" - silly, but somewhat useful */

void buffer_init(long buffer_end);

#define MAJOR(a) (((unsigned)(a))>>8)
#define MINOR(a) ((a)&0xff)

#define NAME_LEN 14
#define ROOT_INO 1

#define I_MAP_SLOTS 8
#define Z_MAP_SLOTS 8
#define SUPER_MAGIC 0x137F

#define NR_OPEN 20
#define NR_INODE 32
#define NR_FILE 64
#define NR_SUPER 8
#define NR_HASH 307
#define NR_BUFFERS nr_buffers
#define BLOCK_SIZE 1024
#define BLOCK_SIZE_BITS 10
#ifndef NULL
#define NULL ((void *) 0)
#endif

#define INODES_PER_BLOCK ((BLOCK_SIZE)/(sizeof (struct d_inode)))
#define DIR_ENTRIES_PER_BLOCK ((BLOCK_SIZE)/(sizeof (struct dir_entry)))

#define PIPE_HEAD(inode) ((inode).i_zone[0])
#define PIPE_TAIL(inode) ((inode).i_zone[1])
#define PIPE_SIZE(inode) ((PIPE_HEAD(inode)-PIPE_TAIL(inode))&(PAGE_SIZE-1))
#define PIPE_EMPTY(inode) (PIPE_HEAD(inode)==PIPE_TAIL(inode))
#define PIPE_FULL(inode) (PIPE_SIZE(inode)==(PAGE_SIZE-1))
#define INC_PIPE(head) \
__asm__("incl %0\n\tandl $4095,%0"::"m" (head))

typedef char buffer_block[BLOCK_SIZE];

struct buffer_head {
	char * b_data;			/* pointer to data block (1024 bytes) */
	unsigned long b_blocknr;	/* block number */
	unsigned short b_dev;		/* device (0 = free) */
	unsigned char b_uptodate;
	unsigned char b_dirt;		/* 0-clean,1-dirty */
	unsigned char b_count;		/* users using this block */
	unsigned char b_lock;		/* 0 - ok, 1 -locked */
	struct task_struct * b_wait;
	struct buffer_head * b_prev;
	struct buffer_head * b_next;
	struct buffer_head * b_prev_free;
	struct buffer_head * b_next_free;
};

/* 磁盘上的固定紧凑 inode 格式 */
struct d_inode {
	unsigned short i_mode;		// 文件类型/权限
	unsigned short i_uid;		// 文件所属用户 uid
	unsigned long i_size;		// 文件大小
	unsigned long i_time;		// 修改时间
	unsigned char i_gid;		// 文件所属用户组 gid
	unsigned char i_nlinks;		// 链接数量
	/*
	 * 块索引（MINIX 文件系统）：在 inode 只有 32 字节的约束下，用
	 * "直接 + 一级间接 + 二级间接" 来支持大文件：
	 *   i_zone[0..6]  7 个直接块号，直接指向数据块
	 *   i_zone[7]     一级间接：指向一个块，块内放 512 个 unsigned short 块号
	 *                 （1024B / 2B = 512），覆盖 512 块
	 *   i_zone[8]     二级间接：指向一个块（放 512 个块号），其中每项再指向一个
	 *                 放 512 个块号的块，覆盖 512*512 = 262144 块
	 * 最大块号 = 7 + 512 + 512*512 = 268231，单文件最大约 256MB。
	 * 换算由 fs/inode.c 的 _bmap() 完成。
	 */
	unsigned short i_zone[9];
};

/* 内存中带引用计数/锁/缓存状态的运行时 inode 副本 */
struct m_inode {
	unsigned short i_mode;
	unsigned short i_uid;
	unsigned long i_size;
	unsigned long i_mtime;
	unsigned char i_gid;
	unsigned char i_nlinks;
	unsigned short i_zone[9];		// 同 d_inode，见上：0..6 直接、7 一级间接、8 二级间接
/* these are in memory also */
	struct task_struct * i_wait;	// 等待者
	unsigned long i_atime;			// 访问时间
	unsigned long i_ctime;			// 创建时间
	unsigned short i_dev;			// 所属设备号
	unsigned short i_num;			// inode 号
	unsigned short i_count;			// 引用计数
	unsigned char i_lock;			// 上锁
	unsigned char i_dirt;			// 脏
	unsigned char i_pipe;
	unsigned char i_mount;			// 这个 inode 是否是挂载点目录
	unsigned char i_seek;
	unsigned char i_update;
};

/* 打开的文件，进程由 fd 来索引这个结构体 */
struct file {
	unsigned short f_mode;		// 文件打开方式（只读、只写、读写）
	unsigned short f_flags;		// O_APPEND 等标志
	unsigned short f_count;		// 引用计数
	struct m_inode * f_inode;	// 指向该文件的 m_inode 的指针
	off_t f_pos;				// 当前读写位置
};

/* 
 * 超级块是文件系统的“全局说明书”：它描述的是一整个文件系统的整体信息，并不针对某个文件
 * 文件系统在磁盘上的整体布局就是由超级块推导出来的
 * 这是内存里的超级块的结构体，附带了运行时信息
 */
struct super_block {
	unsigned short s_ninodes;			// 本文件系统共有多少 inode
	unsigned short s_nzones;			// 共有多少数据块
	unsigned short s_imap_blocks;		// inode 位图占几个块
	unsigned short s_zmap_blocks;		// 数据块位图占几个块
	unsigned short s_firstdatazone;		// 第一个数据块的编号
	unsigned short s_log_zone_size;		// 块大小是 1KB 的 2^n 倍（0.11 里为 0）
	unsigned long s_max_size;			// 单个文件最大能有多大
	unsigned short s_magic;				// 魔数（0x137F），用来判断“这是不是一个有效的 MINIX 文件系统”
/* These are only in memory */
	struct buffer_head * s_imap[8];		// 位图块的 buffer_head 缓存
	struct buffer_head * s_zmap[8];		// 位图块的 buffer_head 缓存
	unsigned short s_dev;				// 这份超级块属于哪个设备
	struct m_inode * s_isup;			// 这个超级块所代表的文件系统的根 inode，
										// 也就是该设备上的 ROOT_INO = 1 号 inode
	struct m_inode * s_imount;			// 挂载点 inode，即这个文件系统被挂载到父文件系统命名空间里的哪个目录上
	unsigned long s_time;
	struct task_struct * s_wait;
	unsigned char s_lock;
	unsigned char s_rd_only;
	unsigned char s_dirt;
};

/*
 * 磁盘上的超级块格式（20 字节，位于文件系统第 1 块）
 * 与 struct super_block 的前 8 个字段等价，read_super() 里用强制类型转换
 * 把这 20 字节整体拷进内存中的 super_block，内存版本后面还有运行时字段
 */
struct d_super_block {
	unsigned short s_ninodes;		// 本文件系统共有多少 inode
	unsigned short s_nzones;		// 共有多少数据块
	unsigned short s_imap_blocks;	// inode 位图占几个块
	unsigned short s_zmap_blocks;	// 数据块位图占几个块
	unsigned short s_firstdatazone;	// 第一个数据块的编号
	unsigned short s_log_zone_size;	// 块大小是 1KB 的 2^n 倍（0.11 里为 0）
	unsigned long s_max_size;		// 单个文件最大能有多大
	unsigned short s_magic;			// 魔数（0x137F），判断是否为有效的 MINIX 文件系统
};

/*
 * 目录项：目录文件里的一条记录（磁盘格式，每项 16 字节，1 个块可放 64 项）
 * 存的是 inode 号而不是指针：目录要落盘，而内存地址每次启动都不同；
 * 用 inode 号后续经 inode 表（由超级块推算位置）找到真正的 d_inode。
 */
struct dir_entry {
	unsigned short inode;		// inode 号（1 ~ s_ninodes，MAX 65535）
	char name[NAME_LEN];		// 文件名，NAME_LEN = 14
};

extern struct m_inode inode_table[NR_INODE];		// 内存 inode 缓存，全系统共享
extern struct file file_table[NR_FILE];				// 全局打开文件表，全系统同时最多 64 个打开的 struct file。
													// 槽满时 sys_open 返回 -EINVAL
extern struct super_block super_block[NR_SUPER];	// 同时最多 8 个已挂载文件系统
extern struct buffer_head * start_buffer;
extern int nr_buffers;

extern void check_disk_change(int dev);
extern int floppy_change(unsigned int nr);
extern int ticks_to_floppy_on(unsigned int dev);
extern void floppy_on(unsigned int dev);
extern void floppy_off(unsigned int dev);
extern void truncate(struct m_inode * inode);
extern void sync_inodes(void);
extern void wait_on(struct m_inode * inode);
extern int bmap(struct m_inode * inode,int block);
extern int create_block(struct m_inode * inode,int block);
extern struct m_inode * namei(const char * pathname);
extern int open_namei(const char * pathname, int flag, int mode,
	struct m_inode ** res_inode);
extern void iput(struct m_inode * inode);
extern struct m_inode * iget(int dev,int nr);
extern struct m_inode * get_empty_inode(void);
extern struct m_inode * get_pipe_inode(void);
extern struct buffer_head * get_hash_table(int dev, int block);
extern struct buffer_head * getblk(int dev, int block);
extern void ll_rw_block(int rw, struct buffer_head * bh);
extern void brelse(struct buffer_head * buf);
extern struct buffer_head * bread(int dev,int block);
extern void bread_page(unsigned long addr,int dev,int b[4]);
extern struct buffer_head * breada(int dev,int block,...);
extern int new_block(int dev);
extern void free_block(int dev, int block);
extern struct m_inode * new_inode(int dev);
extern void free_inode(struct m_inode * inode);
extern int sync_dev(int dev);
extern struct super_block * get_super(int dev);
extern int ROOT_DEV;

extern void mount_root(void);

#endif

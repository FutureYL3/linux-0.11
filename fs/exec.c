/*
 *  linux/fs/exec.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * #!-checking implemented by tytso.
 */

/*
 * Demand-loading implemented 01.12.91 - no need to read anything but
 * the header into memory. The inode of the executable is put into
 * "current->executable", and page faults do the actual loading. Clean.
 *
 * Once more I can proudly say that linux stood up to being changed: it
 * was less than 2 hours work to get demand-loading completely implemented.
 */

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <a.out.h>

#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <asm/segment.h>

extern int sys_exit(int exit_code);
extern int sys_close(int fd);

/*
 * MAX_ARG_PAGES defines the number of pages allocated for arguments
 * and envelope for the new program. 32 should suffice, this gives
 * a maximum env+arg of 128kB !
 */
#define MAX_ARG_PAGES 32

/*
 * create_tables() parses the env- and arg-strings in new user
 * memory and creates the pointer tables from them, and puts their
 * addresses on the "stack", returning the new stack pointer value.
 *
 * create_tables(p, argc, envc)
 *
 * 在新用户空间的“参数页”里把 argv/envp 的指针表建好，摆成 C 启动代码
 * (crt0) 期望的栈布局，然后返回新的栈指针（= 用户初始 ESP）。
 *
 * 输入：p 指向字符串区的开头（这些字符串已由 copy_strings 按 argv[0]、
 *       argv[1]、…、envp[0]、… 的顺序连续存放，各自以 '\0' 结尾）；
 *       argc/envc 是参数个数和环境变量个数。
 * 输出（从高地址到低地址看新栈的内容）：
 *       [字符串区：argv[0]\0 argv[1]\0 ... envp[0]\0 ...]
 *       envp[0], envp[1], ..., NULL      ← envp[] 指针数组
 *       argv[0], argv[1], ..., NULL      ← argv[] 指针数组
 *       envp  ← 指向 envp[] 的指针
 *       argv  ← 指向 argv[] 的指针
 *       argc  ← 参数个数             ← sp 指向这里（新 ESP）
 * 返回 sp（指向 argc 那一格）。
 *
 * 用的是 put_fs_long / get_fs_byte，所以此时 fs 必须已经指向新数据段 0x17。
 */
static unsigned long * create_tables(char * p,int argc,int envc)
{
	unsigned long *argv,*envp;
	unsigned long * sp;

	// 把 p 向下对齐到 4 字节（指针变量要 4 字节对齐）
	sp = (unsigned long *) (0xfffffffc & (unsigned long) p);
	// 在字符串区下面先留出 envp 数组的位置：envc 个指针 + 结尾的 NULL
	sp -= envc+1;
	envp = sp;					// envp 数组首地址
	// 再下面留出 argv 数组的位置：argc 个指针 + 结尾的 NULL
	sp -= argc+1;
	argv = sp;					// argv 数组首地址
	// 继续往下压 3 个字：envp 指针、argv 指针、argc —— 这三项就是 crt0 入口时
	// 在栈上的“函数调用帧”（相当于 main(argc, argv, envp) 的参数）
	put_fs_long((unsigned long)envp,--sp);
	put_fs_long((unsigned long)argv,--sp);
	put_fs_long((unsigned long)argc,--sp);
	// 填 argv[]：因为 args 字符串是从低到高连续存放的，p 依次指向每个串的开头
	while (argc-->0) {
		put_fs_long((unsigned long) p,argv++);		// argv[i] = 该串地址
		while (get_fs_byte(p++)) /* nothing */ ;	// 跳过字符串（直到 '\0' 之后）
	}
	put_fs_long(0,argv);		// argv 数组结尾的 NULL
	// 填 envp[]：紧接着 argv 字符串之后存放
	while (envc-->0) {
		put_fs_long((unsigned long) p,envp++);
		while (get_fs_byte(p++)) /* nothing */ ;
	}
	put_fs_long(0,envp);		// envp 数组结尾的 NULL
	return sp;					// 返回新的栈指针（argc 所在处）
}

/*
 * count() counts the number of arguments/envelopes
 */
static int count(char ** argv)
{
	int i=0;
	char ** tmp;

	if (tmp = argv)
		while (get_fs_long((unsigned long *) (tmp++)))
			i++;

	return i;
}

/*
 * 'copy_string()' copies argument/envelope strings from user
 * memory to free pages in kernel mem. These are in a format ready
 * to be put directly into the top of new user memory.
 *
 * Modified by TYT, 11/24/91 to add the from_kmem argument, which specifies
 * whether the string and the string array are from user or kernel segments:
 * 
 * from_kmem     argv *        argv **
 *    0          user space    user space
 *    1          kernel space  user space
 *    2          kernel space  kernel space
 * 
 * We do this by playing games with the fs segment register.  Since it
 * it is expensive to load a segment register, we try to avoid calling
 * set_fs() unless we absolutely have to.
 *
 * copy_strings(argc, argv, page, p, from_kmem)
 *
 * 把 execve 的参数字符串从用户空间拷进一组临时物理页（page[]，最多 32 页），
 * 按“新用户栈”的格式从高地址往低地址摆好（字符串以 '\0' 结尾，按逆序拷，
 * 所以 argv[0] 最终落在最低地址）。
 *   参数：
 *     argc      —— 要拷的字符串个数
 *     argv      —— 指向字符串指针数组（argv[0..argc-1]）
 *     page[]    —— 存放字符串的物理页数组（页号 = p/PAGE_SIZE）
 *     p         —— 当前“栈顶”偏移（从 32*PAGE_SIZE-4 往下长），返回值是新的 p
 *     from_kmem —— 指针表与字符串本身各在哪个地址空间：
 *                    0 = 指针表(用户) + 字符串(用户)      （普通 execve 的 argv/envp）
 *                    1 = 指针表(内核) + 字符串(用户)      （&filename：内核栈上的指针，
 *                                                          它指向的用户字符串）
 *                    2 = 指针表(内核) + 字符串(内核)      （#! 时的 &i_arg/&i_name）
 * 返回值：新 p（0 表示失败，例如页分配失败或超过 128KB）。
 * 注意它用 fs 段寄存器来“切换地址空间”——get_fs_byte()/get_fs_long() 读的是
 * fs 段，所以必要时临时 set_fs() 切到内核段，然后再切回来。
 */
static unsigned long copy_strings(int argc,char ** argv,unsigned long *page,
		unsigned long p, int from_kmem)
{
	char *tmp, *pag;
	int len, offset = 0;		// offset = 当前字符在页内的写入偏移（<0 表示要换页）
	unsigned long old_fs, new_fs;

	if (!p)
		return 0;	/* bullet-proofing */
	// 记下原来的 fs（用户段），并准备内核数据段选择子
	new_fs = get_ds();
	old_fs = get_fs();
	// from_kmem==2：字符串与指针表都在内核，直接切到内核段
	if (from_kmem==2)
		set_fs(new_fs);
	// 从最后一个字符串往前处理（argc-1 → 0），这样先拷的落在高地址
	while (argc-- > 0) {
		// from_kmem==1：指针表在内核空间（如内核栈上的 &filename），
		// 所以读 argv[argc] 前临时切到内核段，读完后切回用户段读字符串
		if (from_kmem == 1)
			set_fs(new_fs);
		// 取出第 argc 个字符串的地址；为 0 说明 argc 数与数组实际长度不符
		if (!(tmp = (char *)get_fs_long(((unsigned long *)argv)+argc)))
			panic("argc is wrong");
		// 指针表读完了，切回原来的 fs（字符串仍在用户空间）
		if (from_kmem == 1)
			set_fs(old_fs);
		// 先量出这个字符串的长度（含结尾的 '\0'）
		len=0;		/* remember zero-padding */
		do {
			len++;
		} while (get_fs_byte(tmp++));
		// 放不下了（超过 128KB，理论上不该发生）
		if (p-len < 0) {	/* this shouldn't happen - 128kB */
			set_fs(old_fs);
			return 0;
		}
		// 逐字节拷贝：p 递减（向下长），tmp 也递减（从串尾往前），len 递减
		while (len) {
			--p; --tmp; --len;
			// offset 跟踪页内位置；小于 0 说明跨到上一页了
			if (--offset < 0) {
				// 新页的页内偏移：p 对 PAGE_SIZE 取模
				offset = p % PAGE_SIZE;
				// 该页还没分配时去申请（from_kmem==2 时 get_free_page 要用内核段）
				if (from_kmem==2)
					set_fs(old_fs);
				if (!(pag = (char *) page[p/PAGE_SIZE]) &&
				    !(pag = (char *) page[p/PAGE_SIZE] =
				      (unsigned long *) get_free_page())) 
					return 0;		// 没有空闲页 → 失败
				if (from_kmem==2)
					set_fs(new_fs);
			}
			// 把字符放进该页的对应位置
			*(pag + offset) = get_fs_byte(tmp);
		}
	}
	if (from_kmem==2)
		set_fs(old_fs);
	return p;					// 返回新的栈顶偏移
}

/*
 * change_ldt(text_size, page)
 *
 * execve 时“换地址空间”的准备：把当前进程 LDT 的两个用户段限长改成新程序的
 * 大小，并把 execve 期间暂存在 page[] 里的参数字符串页挂到新地址空间顶端。
 *
 *   code_limit = 把 text_size 向上取整到 4KB 页；
 *   data_limit = 固定 0x4000000（64MB）—— 0.11 给每个进程数据段 64MB 的限长，
 *                正好等于进程间线性地址的间距。
 *   （这两个值都是“段大小(字节)”，set_limit 宏内部会做 (limit-1)>>12 写入描述符）
 *   base       = 沿用旧段的 base（= 进程号×64MB，exec 不换进程、不改 base），
 *                只改 limit。
 *
 * 随后把 fs 切到新的用户数据段（0x17），以便 put_page 写入新地址空间；
 * 最后把 page[] 里的页从最高地址起往下逐页挂上去（data_base+data_limit-PAGE_SIZE
 * 是第一页），返回 data_limit 供调用者换算参数指针的绝对地址。
 *
 * 注意：这里只是“改了 LDT 的限长 + 挂上参数页”，新程序的代码/数据页并没有
 * 装进来——它们仍然靠后续缺页（do_no_page）按需从可执行文件读入。
 * page[] 中为空(0)的槽位跳过，不占新地址空间的页。
 */
static unsigned long change_ldt(unsigned long text_size,unsigned long * page)
{
	unsigned long code_limit,data_limit,code_base,data_base;
	int i;

	// 代码段限长：text 大小向上取整到 4KB 页（text+PAGE_SIZE-1 再清掉低 12 位）
	code_limit = text_size+PAGE_SIZE -1;
	code_limit &= 0xFFFFF000;
	// 数据段限长固定 64MB（进程线性区大小，也是每个进程的地址间距）
	data_limit = 0x4000000;
	// 段的基址沿用当前 LDT 里代码段的 base（进程号×64MB）
	code_base = get_base(current->ldt[1]);
	data_base = code_base;
	// 把新限长写进 LDT（数据段和代码段 base 相同，符合 0.11 不支持分离 I&D 的前提）
	set_base(current->ldt[1],code_base);
	set_limit(current->ldt[1],code_limit);
	set_base(current->ldt[2],data_base);
	set_limit(current->ldt[2],data_limit);
/* make sure fs points to the NEW data segment */
	// 重新装载 fs=0x17：段限长刚被 set_limit 改过，而段寄存器的影子缓存里
	// 还是旧值，必须重新加载才会生效；之后的 create_tables（put_fs_long）
	// 和 do_execve 末尾的清零（put_fs_byte）都要通过 fs 访问新数据段
	__asm__("pushl $0x17\n\tpop %%fs"::);
	// 从数据段最高地址开始往下挂参数页：
	// 第一页挂在 data_base+data_limit-PAGE_SIZE，第二页再低一页……
	data_base += data_limit;
	for (i=MAX_ARG_PAGES-1 ; i>=0 ; i--) {
		data_base -= PAGE_SIZE;
		if (page[i])				// 该槽位有页才挂
			put_page(page[i],data_base);
	}
	return data_limit;				// 返回数据段大小，供调用者换算参数指针
}

/*
 * 'do_execve()' executes a new program.
 *
 * do_execve(eip, tmp, filename, argv, envp)
 *
 * execve 系统调用的主实现：把当前进程“原地”替换成新程序。
 *   参数：
 *     eip      —— 指向内核栈上 iret 帧里保存用户 EIP 的槽位的指针
 *                 （由 _sys_execve 的 lea EIP(%esp),%eax 传来）。
 *                 函数最后会改写 eip[0]（新程序入口）和 eip[3]（新用户栈指针），
 *                 于是返回后 iret 回到用户态时就已经在新程序里了。
 *                 eip[1] 是 CS、eip[2] 是 EFLAGS，也用它来校验是否来自用户态。
 *     tmp      —— 没用（是 call _sys_call_table 留下的返回地址那个槽位）。
 *     filename —— 可执行文件名（用户态字符串指针，通过 fs 段读）。
 *     argv/envp—— 参数与环境变量数组（也是用户态指针）。
 *
 * 做三件事：
 *   1. 解析 filename：检查是否是普通文件、有无执行权限；读 inode 的第 0 块看
 *      a.out 头（或 #! 脚本→换成解释器 inode 重新来一遍）。
 *   2. 把 argv/envp 的字符串从用户空间拷到临时分配的内核页里（page[]，
 *      最多 MAX_ARG_PAGES=32 页 = 128KB），按“新用户栈”的布局放好。
 *   3. “过了不再回头”（point of no return）之后：释放旧程序的页表、用
 *      change_ldt 设置新的段限长并把参数页挂进新地址空间、create_tables
 *      在新栈上建 argv/envp 指针表、设置 brk/end_data/end_code/start_stack，
 *      改 eip[0]/eip[3]，返回 0。
 *
 * 返回 0 成功；失败返回负错误码（-ENOENT/-EACCES/-ENOEXEC/-ENOMEM），
 * 失败时旧进程的地址空间完全没动，可以继续运行。
 * 注意：程序代码/数据页并不在这里读入内存——只读了一个块（a.out 头），
 * 真正的页面加载靠后续的缺页处理 do_no_page（demand paging）。
 */
int do_execve(unsigned long * eip,long tmp,char * filename,
	char ** argv, char ** envp)
{
	struct m_inode * inode;			// 可执行文件的 inode
	struct buffer_head * bh;		// 读文件头用的缓冲区
	struct exec ex;					// a.out 文件头结构
	unsigned long page[MAX_ARG_PAGES];	// 临时存放 arg/env 字符串的物理页（最多 32 页）
	int i,argc,envc;				// 循环变量；参数个数、环境变量个数
	int e_uid, e_gid;				// exec 之后新的有效 uid/gid（涉及 setuid/setgid）
	int retval;						// 失败时的错误码
	int sh_bang = 0;				// 是否已经处理过一次 #! 解释器（防止无限递归 & 重复拷字符串）
	// p = 参数区在新用户栈里的“栈顶”位置：最大 32 页，从最高的 4 字节处开始向下长
	unsigned long p=PAGE_SIZE*MAX_ARG_PAGES-4;

	// 校验：eip[1] 是 iret 帧里的 CS，必须等于 0x0f（用户代码段）。
	// 也就是说 execve 只允许从用户态发起；内核态调用会 panic
	if ((0xffff & eip[1]) != 0x000f)
		panic("execve called from supervisor mode");
	// page[] 全清 0，表示这些槽位还没分配页
	for (i=0 ; i<MAX_ARG_PAGES ; i++)	/* clear page-table */
		page[i]=0;
	// 按文件名找到可执行文件的 inode（失败：文件不存在）
	if (!(inode=namei(filename)))		/* get executables inode */
		return -ENOENT;
	// 统计 argv / envp 里的指针个数（以 NULL 结尾）
	argc = count(argv);
	envc = count(envp);
	
restart_interp:
	// 标签：如果是 #! 脚本，这里会换成解释器的 inode 后跳回来重新做一遍
	// 必须是普通文件才能执行
	if (!S_ISREG(inode->i_mode)) {	/* must be regular file */
		retval = -EACCES;
		goto exec_error2;
	}
	// 计算 exec 后的有效 uid/gid：
	//   带 set-uid 位则用文件属主的 uid，否则沿用当前进程的 euid（gid 同理）
	i = inode->i_mode;
	e_uid = (i & S_ISUID) ? inode->i_uid : current->euid;
	e_gid = (i & S_ISGID) ? inode->i_gid : current->egid;
	// 权限检查：把 i_mode 的权限位移到最低 3 位，看“其他用户”的执行位
	//   同属主 → >>6 取属主权限；同组 → >>3 取组权限
	if (current->euid == inode->i_uid)
		i >>= 6;
	else if (current->egid == inode->i_gid)
		i >>= 3;
	// 没有执行权限，且不是 root（root 只要有任意一个执行位即可）→ 不能执行
	if (!(i & 1) &&
	    !((inode->i_mode & 0111) && suser())) {
		retval = -ENOEXEC;
		goto exec_error2;
	}
	// 读可执行文件的第 0 块（前 1KB），里面是 a.out 头
	if (!(bh = bread(inode->i_dev,inode->i_zone[0]))) {
		retval = -EACCES;
		goto exec_error2;
	}
	// 取出 a.out 头（struct exec），它记录代码/数据/bss 大小、入口地址等
	ex = *((struct exec *) bh->b_data);	/* read exec-header */
	// 如果文件开头是 "#!"，说明这不是可执行文件本身，而是脚本（shebang）
	// sh_bang 确保只处理一次（若解释器本身又是脚本，也不再处理）
	if ((bh->b_data[0] == '#') && (bh->b_data[1] == '!') && (!sh_bang)) {
		/*
		 * This section does the #! interpretation.
		 * Sorta complicated, but hopefully it will work.  -TYT
		 */

		char buf[1023], *cp, *interp, *i_name, *i_arg;
		unsigned long old_fs;

		// 取 "#!" 之后的第一行（最多 1022 字节），放到 buf
		strncpy(buf, bh->b_data+2, 1022);
		brelse(bh);				// 前面读的缓冲区不再用
		iput(inode);			// 脚本自身的 inode 用完就放
		buf[1022] = '\0';
		// 找到行尾 '\n'，把它截断；再跳过行首空格/制表符
		if (cp = strchr(buf, '\n')) {
			*cp = '\0';
			for (cp = buf; (*cp == ' ') || (*cp == '\t'); cp++);
		}
		// 没有解释器名字 → 这不是合法脚本
		if (!cp || *cp == '\0') {
			retval = -ENOEXEC; /* No interpreter name found */
			goto exec_error1;
		}
		interp = i_name = cp;	// interp = 整个解释器路径；i_name = 最后一个 '/' 之后的名字
		i_arg = 0;				// 解释器后可选的一个参数，例如 #!/bin/sh -c
		// 扫描解释器名字（到空格/制表符/结尾为止），同时记下最后一段（basename）
		for ( ; *cp && (*cp != ' ') && (*cp != '\t'); cp++) {
 			if (*cp == '/')
				i_name = cp+1;
		}
		// 如果有额外的参数，把名字截断，cp 指向参数
		if (*cp) {
			*cp++ = '\0';
			i_arg = cp;
		}
		/*
		 * OK, we've parsed out the interpreter name and
		 * (optional) argument.
		 */
		// 第一次遇到 #! 时，先把原进程的 envp 和 argv[1..] 拷进参数页
		// （argv[0] 会被换成解释器名字，所以这里 from argc+1 开始，--argc 少拷一个）
		if (sh_bang++ == 0) {
			p = copy_strings(envc, envp, page, p, 0);
			p = copy_strings(--argc, argv+1, page, p, 0);
		}
		/*
		 * Splice in (1) the interpreter's name for argv[0]
		 *           (2) (optional) argument to interpreter
		 *           (3) filename of shell script
		 *
		 * This is done in reverse order, because of how the
		 * user environment and arguments are stored.
		 */
		// 新 argv 的构成（按栈上从高到低的顺序，所以这里反着拷）：
		//   argv[0] = 解释器名（i_name）
		//   argv[1] = 解释器可选参数（i_arg，若有）
		//   argv[2] = 脚本文件名（filename）
		//   argv[3..] = 原 argv[1..]
		p = copy_strings(1, &filename, page, p, 1);	// from_kmem=1：filename 在用户态
		argc++;
		if (i_arg) {
			p = copy_strings(1, &i_arg, page, p, 2);	// i_arg 在内核栈上
			argc++;
		}
		p = copy_strings(1, &i_name, page, p, 2);		// i_name 在内核栈上
		argc++;
		if (!p) {				// 参数页不够（超过 128KB）或分配失败
			retval = -ENOMEM;
			goto exec_error1;
		}
		/*
		 * OK, now restart the process with the interpreter's inode.
		 */
		// 现在把“要执行的文件”换成解释器：在用户态 filename 所在路径里找解释器
		// 的 inode。由于 syscall 里 fs 被设成用户段，查内核字符串时需要临时切到内核段
		old_fs = get_fs();
		set_fs(get_ds());
		if (!(inode=namei(interp))) { /* get executables inode */
			set_fs(old_fs);
			retval = -ENOENT;
			goto exec_error1;
		}
		set_fs(old_fs);
		// 用解释器的 inode 从头再来一遍（重新读它的 a.out 头、做检查）
		goto restart_interp;
	}
	// 不是脚本：释放读头用的缓冲区
	brelse(bh);
	// 校验 a.out 头：
	//   - magic 必须是 ZMAGIC（可执行/可装载）
	//   - 不能有重定位信息（a_trsize/a_drsize 为 0）
	//   - text+data+bss 不超过 48MB（0x3000000）
	//   - 文件大小不能小于 a.out 头 + 符号表 + text/data
	if (N_MAGIC(ex) != ZMAGIC || ex.a_trsize || ex.a_drsize ||
		ex.a_text+ex.a_data+ex.a_bss>0x3000000 ||
		inode->i_size < ex.a_text+ex.a_data+ex.a_syms+N_TXTOFF(ex)) {
		retval = -ENOEXEC;
		goto exec_error2;
	}
	// 本内核要求代码/数据必须从文件第 1 块（1KB）开始：N_TXTOFF 应等于 BLOCK_SIZE
	if (N_TXTOFF(ex) != BLOCK_SIZE) {
		printk("%s: N_TXTOFF != BLOCK_SIZE. See a.out.h.", filename);
		retval = -ENOEXEC;
		goto exec_error2;
	}
	// 非脚本的情况：把 envp 和 argv 的字符串拷进参数页
	// （先 envp 后 argv，因为栈从上往下长：envp 在高地址、argv 在低地址）
	// copy_strings 从数组末尾往前拷，所以最后 argv[0] 在最低地址
	if (!sh_bang) {
		p = copy_strings(envc,envp,page,p,0);
		p = copy_strings(argc,argv,page,p,0);
		if (!p) {
			retval = -ENOMEM;
			goto exec_error2;
		}
	}
/* OK, This is the point of no return */
	// —— 以下开始真正替换进程，前面的错误都还能返回旧程序 ——
	// 换掉“当前可执行文件”的 inode
	if (current->executable)
		iput(current->executable);
	current->executable = inode;
	// 信号处理函数全部恢复默认（exec 后 sigaction 被清零）
	for (i=0 ; i<32 ; i++)
		current->sigaction[i].sa_handler = NULL;
	// 关闭所有带 close-on-exec 标志的 fd
	for (i=0 ; i<NR_OPEN ; i++)
		if ((current->close_on_exec>>i)&1)
			sys_close(i);
	current->close_on_exec = 0;
	// 释放旧程序占用的页表（用户代码段、数据段）
	free_page_tables(get_base(current->ldt[1]),get_limit(0x0f));
	free_page_tables(get_base(current->ldt[2]),get_limit(0x17));
	// 如果该进程刚用过数学协处理器，清掉标记（新程序要重新开始）
	if (last_task_used_math == current)
		last_task_used_math = NULL;
	current->used_math = 0;
	// change_ldt：把 LDT 的段限长改成新程序的大小（代码段按 text 向上取整到页，
	// 数据段固定 64MB），并把 page[] 里那些装着参数字符串的页挂到新地址空间的
	// 顶端（data_base + data_limit - MAX_ARG_PAGES*PAGE_SIZE 起），返回 data_limit。
	// p 原来是“参数区内的偏移(从 32 页顶端往下长)”，现在要换算成用户空间的
	// 绝对地址：p = data_limit - MAX_ARG_PAGES*PAGE_SIZE + p
	// （data_base 与旧进程相同，因为 exec 不换进程、不改段基址）
	p += change_ldt(ex.a_text,page)-MAX_ARG_PAGES*PAGE_SIZE;
	// 在参数页里建 argv[]/envp[] 指针表：把指向每个字符串的指针、以及 argc、
	// argv、envp 三个值压到“栈”上，返回新的栈指针 p（此后就是用户 ESP）
	p = (unsigned long) create_tables((char *)p,argc,envc);
	// 设置进程的代码/数据/bss 边界：
	//   end_code = a_text, end_data = a_text+a_data, brk = a_text+a_data+a_bss
	current->brk = ex.a_bss +
		(current->end_data = ex.a_data +
		(current->end_code = ex.a_text));
	// 记下初始用户栈所在的页（页对齐的栈顶地址）
	current->start_stack = p & 0xfffff000;
	// 应用 set-uid / set-gid 得到的新 euid/egid
	current->euid = e_uid;
	current->egid = e_gid;
	// 把 text+data 所在最后一页的剩余部分清零（bss 初始为 0 的语义）
	i = ex.a_text+ex.a_data;
	while (i&0xfff)
		put_fs_byte(0,(char *) (i++));
	// 改写返回现场：eip[0] = 新程序入口地址；eip[3] = 新用户栈指针
	// 之后 _system_call 的 ret_from_sys_call → iret 就会跳到新程序入口
	eip[0] = ex.a_entry;		/* eip, magic happens :-) */
	eip[3] = p;			/* stack pointer */
	return 0;
exec_error2:
	iput(inode);
exec_error1:
	// 失败：释放临时分配的参数页，返回错误码（旧进程完好）
	for (i=0 ; i<MAX_ARG_PAGES ; i++)
		free_page(page[i]);
	return(retval);
}

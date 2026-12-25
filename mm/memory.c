/*
 *  linux/mm/memory.c
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * demand-loading started 01.12.91 - seems it is high on the list of
 * things wanted, and it should be easy to implement. - Linus
 */

/*
 * Ok, demand-loading was easy, shared pages a little bit tricker. Shared
 * pages started 02.12.91, seems to work. - Linus.
 *
 * Tested sharing by executing about 30 /bin/sh: under the old kernel it
 * would have taken more than the 6M I have free, but it worked well as
 * far as I could see.
 *
 * Also corrected some "invalidate()"s - I wasn't doing enough of them.
 */

#include <signal.h>

#include <asm/system.h>

#include <linux/sched.h>
#include <linux/head.h>
#include <linux/kernel.h>

volatile void do_exit(long code);

static inline volatile void oom(void)
{
	printk("out of memory\n\r");
	do_exit(SIGSEGV);
}

#define invalidate() \
__asm__("movl %%eax,%%cr3"::"a" (0))

/*
 * 内核内存布局：
 * 0x000000 ┬ 内核镜像（代码/数据/页表）
 * 0x0A0000 ┼ 640KB~1MB 保留（显存/ROM）
 * 0x100000 ┼─────────────── 1MB（mem_map[0] 起点）
 *          │ 磁盘缓冲区（buffer_memory_end 之前，USED）
 *          │                    ← buffer_memory_end (1/2/4MB)
 *          │ 主内存：mem_map 标 0 的空闲页
 * memory_end ┴ ← 1MB + EXT_MEM_K（≤16MB）
 */

/* these are not to be changed without changing head.s etc */
#define LOW_MEM 0x100000					// 1MB
#define PAGING_MEMORY (15*1024*1024)		// 15MB
#define PAGING_PAGES (PAGING_MEMORY>>12)	// 3840 项
#define MAP_NR(addr) (((addr)-LOW_MEM)>>12)
#define USED 100

#define CODE_SPACE(addr) ((((addr)+4095)&~4095) < \
current->start_code + current->end_code)

static long HIGH_MEMORY = 0;

#define copy_page(from,to) \
__asm__("cld ; rep ; movsl"::"S" (from),"D" (to),"c" (1024):"cx","di","si")

static unsigned char mem_map [ PAGING_PAGES ] = {0,};

/*
 * Get physical address of first (actually last :-) free page, and mark it
 * used. If no free pages left, return 0.
 */
unsigned long get_free_page(void)
{
register unsigned long __res asm("ax");

__asm__("std ; repne ; scasb\n\t"
	"jne 1f\n\t"
	"movb $1,1(%%edi)\n\t"
	"sall $12,%%ecx\n\t"
	"addl %2,%%ecx\n\t"
	"movl %%ecx,%%edx\n\t"
	"movl $1024,%%ecx\n\t"
	"leal 4092(%%edx),%%edi\n\t"
	"rep ; stosl\n\t"
	"movl %%edx,%%eax\n"
	"1:"
	:"=a" (__res)
	:"0" (0),"i" (LOW_MEM),"c" (PAGING_PAGES),
	"D" (mem_map+PAGING_PAGES-1)
	:"di","cx","dx");
return __res;
}

/*
 * Free a page of memory at physical address 'addr'. Used by
 * 'free_page_tables()'
 */
void free_page(unsigned long addr)
{
	if (addr < LOW_MEM) return;
	if (addr >= HIGH_MEMORY)
		panic("trying to free nonexistent page");
	addr -= LOW_MEM;
	addr >>= 12;
	if (mem_map[addr]--) return;
	mem_map[addr]=0;
	panic("trying to free free page");
}

/*
 * This function frees a continuos block of page tables, as needed
 * by 'exit()'. As does copy_page_tables(), this handles only 4Mb blocks.
 */
int free_page_tables(unsigned long from,unsigned long size)
{
	unsigned long *pg_table;
	unsigned long * dir, nr;

	if (from & 0x3fffff)
		panic("free_page_tables called with wrong alignment");
	if (!from)
		panic("Trying to free up swapper memory space");
	size = (size + 0x3fffff) >> 22;
	dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
	for ( ; size-->0 ; dir++) {
		if (!(1 & *dir))
			continue;
		pg_table = (unsigned long *) (0xfffff000 & *dir);
		for (nr=0 ; nr<1024 ; nr++) {
			if (1 & *pg_table)
				free_page(0xfffff000 & *pg_table);
			*pg_table = 0;
			pg_table++;
		}
		free_page(0xfffff000 & *dir);
		*dir = 0;
	}
	invalidate();
	return 0;
}

/*
 *  Well, here is one of the most complicated functions in mm. It
 * copies a range of linerar addresses by copying only the pages.
 * Let's hope this is bug-free, 'cause this one I don't want to debug :-)
 *
 * Note! We don't copy just any chunks of memory - addresses have to
 * be divisible by 4Mb (one page-directory entry), as this makes the
 * function easier. It's used only by fork anyway.
 *
 * NOTE 2!! When from==0 we are copying kernel space for the first
 * fork(). Then we DONT want to copy a full page-directory entry, as
 * that would lead to some serious memory waste - we just copy the
 * first 160 pages - 640kB. Even that is more than we need, but it
 * doesn't take any more memory - we don't copy-on-write in the low
 * 1 Mb-range, so the pages can be shared with the kernel. Thus the
 * special case for nr=xxxx.
 */

 /*
  * 把线性地址区间 [from, from+size) 的页表复制到 [to, ...)，但不复制页内容，
  * 而是让父子共享同一批物理页，并把父、子双方的 PTE 都置为只读（写时复制）。
  * 只在 fork() 的 copy_mem 里被调用。
  */
int copy_page_tables(unsigned long from,unsigned long to,long size)
{
	unsigned long * from_page_table;
	unsigned long * to_page_table;
	unsigned long this_page;
	unsigned long * from_dir, * to_dir;
	unsigned long nr;

	if ((from&0x3fffff) || (to&0x3fffff))	// 两个地址必须 4MB 对齐
		panic("copy_page_tables called with wrong alignment");
	/* 把内存地址先右移 20 位再去掉低两位，得到内存地址对应的页目录项的字节偏移 */
	// 因为页目录存在物理地址 0，所以得到的这个字节偏移就是页目录项在内存中的地址，可以直接当做指针用
	from_dir = (unsigned long *) ((from>>20) & 0xffc); /* _pg_dir = 0 */
	to_dir = (unsigned long *) ((to>>20) & 0xffc);
	// 算需要多少个页目录项（每个页目录项对应 4MB 内存），向上取整
	size = ((unsigned) (size+0x3fffff)) >> 22;	// 加上 22 位全 1 再右移 22 位 -> 以 22 位全 1（4MB）为除数向上取整
	// 外层循环，遍历每个 PDE，一个管 4MB
	for( ; size-->0 ; from_dir++,to_dir++) {
		if (1 & *to_dir)		// 子进程对应位置的 PDE 的 bit0 位 1（已存在），则报错
			panic("copy_page_tables: already exist");
		if (!(1 & *from_dir))	// 父进程对应位置的 PDE 的 bit0 位 0（不存在），则跳过
			continue;
		// 拿 PDE 指向的页表的页帧地址（页表也存在页里）
		from_page_table = (unsigned long *) (0xfffff000 & *from_dir);
		// 拿一页空闲页来存放子进程的页表
		if (!(to_page_table = (unsigned long *) get_free_page()))
			return -1;	/* Out of memory, see freeing */
		// 子进程的 PDE 指向刚分配的子进程的页表，且置为存在（bit0=1）、只读（bit1=0）、用户态可访问（bit2=1）
		*to_dir = ((unsigned long) to_page_table) | 7;
		// 当 from == 0 时，也就是要复制任务 0 的页表时，只复制前 0xA0 = 160 个 PTE，覆盖 640KB
		// 原因是任务 0 的“用户空间”就是低端 640KB 的内核区，没必要把 4MB 全扫一遍
		// 对于其他任务，复制 1024 个 PTE，覆盖 4MB
		nr = (from==0)?0xA0:1024;
		// 内层循环，遍历每个 PDE 对应的页表的每个 PTE，一个管 4KB
		for ( ; nr-- > 0 ; from_page_table++,to_page_table++) {
			this_page = *from_page_table;
			if (!(1 & this_page))	// 如果这一页在父进程页表里不存在，则跳过
				continue;
			this_page &= ~2;		//  把该 PTE 的 R/W 位（bit1）清零，使该页变为只读
			*to_page_table = this_page;	// 安装 PTE
			if (this_page > LOW_MEM) { 	// 只处理 1MB 以上的页（低于 1MB 的内核页永远共享，不参与 COW）
				*from_page_table = this_page; // 让父进程的 PTE 也变为只读
				this_page -= LOW_MEM; 	// 减 1MB，对齐 mem_map 的起点
				this_page >>= 12;		// 除以 4KB，得页帧号（低 12 位标志被移掉）
				mem_map[this_page]++;	// 该物理页多了一个使用者
			}
		}
	}
	// invalidate() 展开后就是 movl $0, %cr3。
	// 由于 CR3 始终是 0，这次重新装载不会改变页目录，但会让 CPU 清空 TLB 中缓存的所有页表项翻译。
	// 这么做是因为刚刚改过了页表，父进程和子进程的页表都变了，原来的 TLB 缓存已经过期了。
	invalidate();
	return 0;
}

/*
 * This function puts a page in memory at the wanted address.
 * It returns the physical address of the page gotten, 0 if
 * out of memory (either when trying to access page-table or
 * page.)
 *
 * put_page(page, address)
 *
 * 把物理页 page 挂到线性地址 address 对应的页表项(PTE)上：
 *   1. 取 address 对应的页目录项 PDE；如果该 PDE 的 P=0（还没有页表），
 *      先分配一页当新的页表并写进 PDE（标志 P|RW|US=7）；
 *   2. 再把 address 对应的 PTE 设成 page|7（P|RW|US 全开）。
 * 成功返回 page；失败（分配页表时没有空闲页）返回 0。
 * 注意 address 是“线性地址”；本函数直接计算出 PDE/PTE 在内存中的地址并改写
 * （0.11 里页目录在物理 0，页表也在恒等映射的低端内存里，可直接当指针用）。
 * 这页此前若不存在(P=0)，TLB 里不会有它的旧翻译，所以不需要 invalidate。
 */
unsigned long put_page(unsigned long page,unsigned long address)
{
	unsigned long tmp, *page_table;

/* NOTE !!! This uses the fact that _pg_dir=0 */

	// 检查 1：page 必须在 mem_map 管理的范围内（1MB ~ HIGH_MEMORY），否则只警告
	if (page < LOW_MEM || page >= HIGH_MEMORY)
		printk("Trying to put page %p at %p\n",page,address);
	// 检查 2：page 的引用计数应为 1（刚分配、只归当前使用者），否则警告
	if (mem_map[(page-LOW_MEM)>>12] != 1)
		printk("mem_map disagrees with %p at %p\n",page,address);
	// 取 address 所在 PDE 的地址：页目录内偏移 = 目录索引×4 = (address>>20)&0xffc
	// （页目录在物理 0，所以这个偏移直接就是它的指针）
	page_table = (unsigned long *) ((address>>20) & 0xffc);
	// PDE 的 P 位为 1 → 这张页表已存在
	if ((*page_table)&1)
		// 取出页表基址（清掉 PDE 低 12 位的标志），指向页表
		page_table = (unsigned long *) (0xfffff000 & *page_table);
	else {
		// PDE 的 P=0：该 4MB 区的页表还没建 → 分配一页当页表
		if (!(tmp=get_free_page()))
			return 0;				// 没有空闲页 → 挂页失败
		*page_table = tmp|7;			// 新页表地址写进 PDE，标志 P|RW|US
		page_table = (unsigned long *) tmp;	// page_table 现在指向这张新页表
	}
	// 把 page 写进对应 PTE：页表内下标 = (address>>12)&0x3ff，
	// 值 = page | 7（P|RW|US 全开）
	page_table[(address>>12) & 0x3ff] = page | 7;
/* no need to invalidate */
	return page;						// 返回挂上的物理页地址（失败为 0）
}

/*
 * un_wp_page(table_entry)
 *
 * “解除写保护”一个页：拿到某个 PTE 的地址后，把本该只读的页变成可写，
 * 这就是写时复制(COW)的实际执行者。被调用的时机有两处：
 *   1. do_wp_page：用户写了只读页触发 #PF（错误码 bit0=1）→ 这里处理；
 *   2. write_verify：系统调用要往用户缓冲区写数据前，提前把只读页拆开。
 *
 * 分两种情况：
 *   A. 该物理页只有自己在用（mem_map[MAP_NR(old)]==1）→ 不必复制，
 *      直接给 PTE 置 R/W=1 即可。
 *   B. 被多方共享（典型是 fork 后的父子共享页）→ 分配一个新页，
 *      把老页内容拷过去，把 PTE 指向新页并置 P|R/W|U/S=1，
 *      老页引用计数减一。
 */
void un_wp_page(unsigned long * table_entry)
{
	unsigned long old_page,new_page;

	// old_page = PTE 里存的物理页帧地址（去掉低 12 位标志）
	old_page = 0xfffff000 & *table_entry;
	// 情况 A：是老内存区(>=1MB)的页，且 mem_map 显示只有这一个引用
	if (old_page >= LOW_MEM && mem_map[MAP_NR(old_page)]==1) {
		*table_entry |= 2;	// 只把 PTE 的 R/W 位置 1，变成可写
		invalidate();		// 重载 CR3 刷新 TLB（CR3 恒为 0，只为冲 TLB）
		return;				// 不用复制，直接返回
	}
	// 情况 B：共享页（或低端内核页），需要给调用者一份私有副本
	if (!(new_page=get_free_page()))	// 从 mem_map 找一页空闲物理页
		oom();							// 没内存了：打印并 do_exit(SIGSEGV)
	// 老页不再被本进程引用：引用计数减一
	// （低于 LOW_MEM 的页不在 mem_map 里，跳过）
	if (old_page >= LOW_MEM)
		mem_map[MAP_NR(old_page)]--;
	// 本页的 PTE 改指向新页，标志置 7 = P(1) | R/W | U/S
	*table_entry = new_page | 7;
	invalidate();					// 页表改了，刷新 TLB
	copy_page(old_page,new_page);	// 把老页 4KB 内容拷到新页（rep movsl）
}

/*
 * This routine handles present pages, when users try to write
 * to a shared page. It is done by copying the page to a new address
 * and decrementing the shared-page counter for the old page.
 *
 * If it's in code space we exit with a segment error.
 *
 * do_wp_page(error_code, address)
 *
 * 写保护缺页（#PF 错误码 bit0=1，P=1 但 R/W=0）的处理入口，由
 * mm/page.s 的 _page_fault 调用。address 是引发缺页的线性地址（来自 CR2）。
 * 它只负责把 address 换算成对应的 PTE 在内存中的地址，再交给 un_wp_page 去
 * 真正“解除写保护”。error_code 在本函数里没有用到（分派时 _page_fault
 * 已根据它的 bit0 选出了这个函数）。
 */
void do_wp_page(unsigned long error_code,unsigned long address)
{
	// 这段被 #if 0 关掉了：理论上写代码段应该判成 SIGSEGV，
	// 但当时的 estdio 库会写代码区，所以先不做这个检查
#if 0
/* we cannot do this yet: the estdio library writes to code space */
/* stupid, stupid. I really want the libc.a from GNU */
	if (CODE_SPACE(address))
		do_exit(SIGSEGV);
#endif
	// 计算 address 对应的 PTE 地址：
	//   (address>>20)&0xffc → 页目录项 PDE 的地址（页目录在 0）
	//   0xfffff000 & *PDE   → PDE 里存的页表基址（去掉低 12 位标志）
	//   (address>>10)&0xffc → PTE 在页表内的字节偏移（页表索引×4）
	//   两者相加 → 该页的 PTE 地址，交给 un_wp_page 改写
	un_wp_page((unsigned long *)
		(((address>>10) & 0xffc) + (0xfffff000 &
		*((unsigned long *) ((address>>20) &0xffc)))));

}

void write_verify(unsigned long address)
{
	unsigned long page;

	if (!( (page = *((unsigned long *) ((address>>20) & 0xffc)) )&1))
		return;
	page &= 0xfffff000;
	page += ((address>>10) & 0xffc);
	if ((3 & *(unsigned long *) page) == 1)  /* non-writeable, present */
		un_wp_page((unsigned long *) page);
	return;
}

void get_empty_page(unsigned long address)
{
	unsigned long tmp;

	if (!(tmp=get_free_page()) || !put_page(tmp,address)) {
		free_page(tmp);		/* 0 is ok - ignored */
		oom();
	}
}

/*
 * try_to_share() checks the page at address "address" in the task "p",
 * to see if it exists, and if it is clean. If so, share it with the current
 * task.
 *
 * NOTE! This assumes we have checked that p != current, and that they
 * share the same executable.
 *
 * try_to_share(address, p)
 *
 * 尝试让当前进程(current)与进程 p 共享同一物理页（两者运行同一个可执行文件）。
 * address 是该页在数据空间中的偏移（= 线性地址 - start_code，页对齐）。
 * 判定条件：p 的该页已装入且是“干净”的（存在、且没被写过）。
 * 满足则：把 p 的 PTE 改成只读，当前进程的 PTE 指向同一物理页（也由 PTE
 * 原样复制得到，因此也是只读），双方共享；并把 mem_map 中该物理页的引用
 * 计数加一。之后谁写这一页就会触发写时复制(un_wp_page)拆成私有页。
 * 返回 1 表示共享成功（调用者 do_no_page 直接返回），0 表示不满足条件，
 * 调用者只好自己分配并读盘。
 */
static int try_to_share(unsigned long address, struct task_struct * p)
{
	unsigned long from;
	unsigned long to;
	unsigned long from_page;
	unsigned long to_page;
	unsigned long phys_addr;

	// 算出两个进程中该页对应的 PDE 的地址（页目录在物理 0，故可直接当指针用）：
	//   (address>>20)&0xffc 得到 address 的目录索引×4；
	//   (start_code>>20)&0xffc 得到该进程地址空间基址的目录索引×4；
	//   两者相加 = 该页在（线性地址=start_code+address）处的 PDE 偏移。
	//   因为 start_code = 进程号×64MB，是 64MB 对齐的，所以页表内索引
	//   （低 22 位）完全由 address 决定，两个进程在同一张页表里用的是同一偏移。
	// 算 current 和进程 p 的 PDE
	from_page = to_page = ((address>>20) & 0xffc);
	from_page += ((p->start_code>>20) & 0xffc);
	to_page += ((current->start_code>>20) & 0xffc);
/* is there a page-directory at from? */
	// 取 p 的 PDE 内容
	from = *(unsigned long *) from_page;
	// 进程 p 的 PDE 不存在（P=0）：说明 p 连该 4MB 段的页表都没建，该页肯定没有
	if (!(from & 1))
		return 0;
	// 算进程 p 的 PTE 地址：PDE 内容 & 0xfffff000 = 页表基址，
	// 加上 (address>>10)&0xffc = 页表索引×4 = PTE 在页表中的偏移
	// 算进程 p 的 PTE
	from &= 0xfffff000;
	from_page = from + ((address>>10) & 0xffc);
	phys_addr = *(unsigned long *) from_page;
/* is the page clean and present? */
	// 检查 p 的 PTE：bit0(P)=1 且 bit6(D 脏位)=0，即“存在且干净”
	// （0x41 = P + D；& 0x41 == 0x01 表示 P=1、D=0）
	// 这一页存在且干净？
	if ((phys_addr & 0x41) != 0x01)
		return 0;
	// 取出物理页帧地址（去掉标志位）
	phys_addr &= 0xfffff000;
	// 必须是 mem_map 管理的页（1MB 以上且在高内存范围内）；
	// 低于 1MB 的是内核共享页，不参与共享/计数
	if (phys_addr >= HIGH_MEMORY || phys_addr < LOW_MEM)
		return 0;
	// 取 current 的 PDE 内容
	to = *(unsigned long *) to_page;
	// current 进程的 PDE 存在吗？不存在则分配一页作为页表，写入 PDE(to|7：P|RW|US)
	if (!(to & 1))
		if (to = get_free_page())
			*(unsigned long *) to_page = to | 7;
		else
			oom();
	// 取 current 的页表基址，算出它这一页的 PTE 地址
	to &= 0xfffff000;
	to_page = to + ((address>>10) & 0xffc);
	// 正常情况下 current 的该 PTE 应为空（缺页异常才进来）；若已有说明状态错乱
	if (1 & *(unsigned long *) to_page)
		panic("try_to_share: to_page already exists");
/* share them: write-protect */
	// 把 p 的 PTE 清掉 R/W 位（变只读）；再把整个 PTE（同一物理页帧 + 只读标志）
	// 复制到 current 的 PTE 中 → 两个进程的 PTE 指向同一物理页，都是只读
	*(unsigned long *) from_page &= ~2;
	*(unsigned long *) to_page = *(unsigned long *) from_page;
	// 页表被改过，重载 CR3 刷新 TLB（p 那侧的 R/W 变了）
	invalidate();
	// 该物理页现在多了一个引用：mem_map 引用计数 +1
	phys_addr -= LOW_MEM;
	phys_addr >>= 12;
	mem_map[phys_addr]++;
	return 1;
}

/*
 * share_page() tries to find a process that could share a page with
 * the current one. Address is the address of the wanted page relative
 * to the current data space.
 *
 * We first check if it is at all feasible by checking executable->i_count.
 * It should be >1 if there are other tasks sharing this inode.
 *
 * share_page(address)
 *
 * 缺页时先试着“搭便车”：如果别的进程也在跑同一个可执行文件、并且那一页
 * 已经在内存里（且干净），就直接把它的物理页共享过来，省一次读盘。
 * address 是缺页在数据空间中的偏移（页对齐，地址 - start_code）。
 * 遍历所有其他任务，逐个调 try_to_share() 尝试共享；找到一个成功就返回 1
 * （调用者 do_no_page 可以直接返回）。找不到返回 0，调用者自己去读盘。
 */
static int share_page(unsigned long address)
{
	struct task_struct ** p;

	// 没有可执行文件（例如从未 execve 的进程）：无从共享
	if (!current->executable)
		return 0;
	// executable inode 的引用数 < 2：说明除了自己没别的进程在用它，
	// 不可能有同程序的进程可共享，直接放弃（这是快速路径，避免白扫一遍）
	if (current->executable->i_count < 2)
		return 0;
	// 从 task[63] 倒着遍历到 task[1]（不含 task[0]）
	for (p = &LAST_TASK ; p > &FIRST_TASK ; --p) {
		if (!*p)				// 空槽位，跳过
			continue;
		if (current == *p)		// 自己，跳过
			continue;
		// 不是在跑同一个可执行文件的进程，跳过
		// （注意比较的是 inode 指针，同一个文件被 open 多次得到同一缓存 inode）
		if ((*p)->executable != current->executable)
			continue;
		// 试着和 *p 共享这一页：成功(返回 1)就直接返回 1
		if (try_to_share(address,*p))
			return 1;
	}
	// 所有候选都试过，没有可共享的页
	return 0;
}

/*
 * do_no_page(error_code, address)
 *
 * “页不存在”（#PF 错误码 bit0=0，P=0）的缺页处理入口，由 mm/page.s 的
 * _page_fault 调用。address 是引发缺页的线性地址（来自 CR2）。
 * 它负责给这个地址装入/分配一页，并写进当前进程的页表，之后返回、iret 重试指令。
 *
 * 分两条路：
 *   1. 该地址属于可执行文件的内容区（start_code <= addr < end_data）：
 *      先试与同程序的别的进程共享（share_page），否则分配空闲页，
 *      按页内偏移算出文件块号、从可执行文件读盘装入，并把最后一页超出
 *      文件末尾的部分清零，最后 put_page 挂进页表。
 *   2. 其余地址（bss、堆、栈等匿名区，或进程没有可执行文件）：
 *      get_empty_page 分配一页清零内存挂上去。
 */
void do_no_page(unsigned long error_code,unsigned long address)
{
	int nr[4];
	unsigned long tmp;
	unsigned long page;
	int block,i;

	address &= 0xfffff000;				// 页内偏移清零，取页首线性地址
	// tmp = 该页在进程数据空间中的偏移（相对代码段起点 start_code）
	tmp = address - current->start_code;
	// 没有可执行文件，或者该页超出了文件的 end_data（属于 bss/堆/栈）：
	// 分配一页清零的空页（匿名页）挂上去即可
	if (!current->executable || tmp >= current->end_data) {
		get_empty_page(address);
		return;
	}
	// 属于可执行文件的内容：先试着和别的（跑同一程序的）进程共享这一页，
	// 成功就直接返回（页表已由 try_to_share 填好）
	if (share_page(tmp))
		return;
	// 否则分配一页空闲物理页（失败则内存不足，杀进程）
	if (!(page = get_free_page()))
		oom();
/* remember that 1 block is used for header */
	// 可执行文件的第 0 块是 a.out 头（1KB），数据从文件第 1 块起；
	// 本页对应逻辑块号 block = 1 + tmp/1024
	block = 1 + tmp/BLOCK_SIZE;
	// 一页 4KB = 4 个 1KB 块，逐个用 bmap 从 inode 的块索引结构查出磁盘块号
	for (i=0 ; i<4 ; block++,i++)
		nr[i] = bmap(current->executable,block);
	// 一次把这些块读入内存 page（先全部提交请求再等，比逐块读快）
	bread_page(page,current->executable->i_dev,nr);
	// 若这是最后一页且文件在页中间就结束了：把超出 end_data 的部分清零
	// i = 本页末端与 end_data 的差；若 >0 就从页尾往前清 i 个字节
	i = tmp + 4096 - current->end_data;
	tmp = page + 4096;
	while (i-- > 0) {
		tmp--;
		*(char *)tmp = 0;
	}
	// 把这一页挂进当前进程的页表（PDE 不存在时 put_page 会先分配页表页）
	if (put_page(page,address))
		return;
	// 挂不进去（通常是分配页表失败）：归还刚拿的页并报内存不足
	free_page(page);
	oom();
}

/* mem_map[] 只覆盖 1MB~16MB（3840 项）
 *
 * 这 3840 项里，落在内核+缓冲区（1MB ~ start_mem）的保持 USED 占用
 * 只有 start_mem ~ end_mem 这段被标 0 空闲
 */
void mem_init(long start_mem, long end_mem)
{
	int i;

	HIGH_MEMORY = end_mem;
	// 标记所有内存页为已使用
	for (i=0 ; i<PAGING_PAGES ; i++)
		mem_map[i] = USED;
	i = MAP_NR(start_mem);
	end_mem -= start_mem;
	end_mem >>= 12;
	while (end_mem-->0)
		mem_map[i++]=0;
}

void calc_mem(void)
{
	int i,j,k,free=0;
	long * pg_tbl;

	for(i=0 ; i<PAGING_PAGES ; i++)
		if (!mem_map[i]) free++;
	printk("%d pages free (of %d)\n\r",free,PAGING_PAGES);
	for(i=2 ; i<1024 ; i++) {
		if (1&pg_dir[i]) {
			pg_tbl=(long *) (0xfffff000 & pg_dir[i]);
			for(j=k=0 ; j<1024 ; j++)
				if (pg_tbl[j]&1)
					k++;
			printk("Pg-dir[%d] uses %d pages\n",i,k);
		}
	}
}

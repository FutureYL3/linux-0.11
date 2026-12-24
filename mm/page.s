/*
 *  linux/mm/page.s
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 * page.s contains the low-level page-exception code.
 * the real work is done in mm.c
 */

.globl _page_fault

/*
 * _page_fault —— 缺页异常（#PF，向量 14）的处理入口
 *
 * CPU 进入时，内核栈上已有它压好的现场：
 *   0(%esp) 错误码   —— bit0=0 表示页不存在(缺页/未映射)，bit0=1 表示页存在但权限不符(写只读页)
 *   4(%esp) EIP、8(%esp) CS、12(%esp) EFLAGS ...
 * 同时 CPU 把出错的线性地址放入 CR2。
 * 这里只做现场保存和分派，真正的修复在 mm/memory.c 的 do_no_page / do_wp_page。
 */
_page_fault:
	// 把错误码从栈顶取出放到 eax，同时把原先 eax 的值放回栈顶——
	// 这样后面 pop 恢复时 eax 能还原成进入异常前的值
	xchgl %eax,(%esp)
	pushl %ecx
	pushl %edx
	push %ds
	push %es
	push %fs
	movl $0x10,%edx		// ds/es/fs 都切到内核数据段
	mov %dx,%ds
	mov %dx,%es
	mov %dx,%fs
	movl %cr2,%edx		// 读出引发缺页的线性地址
	pushl %edx			// 参数2：address
	pushl %eax			// 参数1：error_code
	testl $1,%eax		// 看错误码 bit0
	jne 1f				// bit0=1：页存在但写保护 → do_wp_page（写时复制）
	call _do_no_page	// bit0=0：页不存在 → do_no_page（分配/换入页）
	jmp 2f
1:	call _do_wp_page
2:	addl $8,%esp		// 丢掉两个参数
	pop %fs
	pop %es
	pop %ds
	popl %edx
	popl %ecx
	popl %eax			// 栈顶这一格是开头 xchgl 换进来的 old eax，也就顺带把错误码丢掉了
	iret				// 弹出 EIP/CS/EFLAGS（可能还有 ESP/SS），重新执行出错指令

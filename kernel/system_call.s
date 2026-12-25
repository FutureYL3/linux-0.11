/*
 *  linux/kernel/system_call.s
 *
 *  (C) 1991  Linus Torvalds
 */

/*
 *  system_call.s  contains the system-call low-level handling routines.
 * This also contains the timer-interrupt handler, as some of the code is
 * the same. The hd- and flopppy-interrupts are also here.
 *
 * NOTE: This code handles signal-recognition, which happens every time
 * after a timer-interrupt and after each system call. Ordinary interrupts
 * don't handle signal-recognition, as that would clutter them up totally
 * unnecessarily.
 *
 * Stack layout in 'ret_from_system_call':
 *
 *	 0(%esp) - %eax
 *	 4(%esp) - %ebx
 *	 8(%esp) - %ecx
 *	 C(%esp) - %edx
 *	10(%esp) - %fs
 *	14(%esp) - %es
 *	18(%esp) - %ds
 *	1C(%esp) - %eip
 *	20(%esp) - %cs
 *	24(%esp) - %eflags
 *	28(%esp) - %oldesp
 *	2C(%esp) - %oldss
 */

SIG_CHLD	= 17

EAX		= 0x00
EBX		= 0x04
ECX		= 0x08
EDX		= 0x0C
FS		= 0x10
ES		= 0x14
DS		= 0x18
EIP		= 0x1C
CS		= 0x20
EFLAGS		= 0x24
OLDESP		= 0x28
OLDSS		= 0x2C

state	= 0		# these are offsets into the task-struct.
counter	= 4
priority = 8
signal	= 12
sigaction = 16		# MUST be 16 (=len of sigaction)
blocked = (33*16)

# offsets within sigaction
sa_handler = 0
sa_mask = 4
sa_flags = 8
sa_restorer = 12

nr_system_calls = 72

/*
 * Ok, I get parallel printer interrupts while using the floppy for some
 * strange reason. Urgel. Now I just ignore them.
 */
.globl _system_call,_sys_fork,_timer_interrupt,_sys_execve
.globl _hd_interrupt,_floppy_interrupt,_parallel_interrupt
.globl _device_not_available, _coprocessor_error

.align 2
bad_sys_call:
	movl $-1,%eax
	iret
.align 2
reschedule:
	pushl $ret_from_sys_call # 给 _schedule 准备一条返回到 ret_from_sys_call 的返回地址
	jmp _schedule
.align 2
/*
 * int 0x80 进入 system_call 这个中断 handler 之前，硬件自动做了如下内容：
 * 1. 用 eax 作向量查 IDT[0x80] 相应的描述符
 * 2. 门描述符里 DPL=3、P=1，允许 CPL=3 来触发，于是判定这个中断是允许的
 * 3. 门描述符里的段选择子指向内核代码段，需要切栈
 * 4. 经 TR 找到当前 TSS，取 ss0:esp0 换成内核栈
 * 5. 在内核栈上压入 ss, esp, eflags, cs, eip，保存部分用户态寄存器上下文
 * 6. CS←0x08, EIP←system_call，下一条指令跳到 system_call
 */
_system_call:
	cmpl $nr_system_calls-1,%eax # 检查调用号合法
	ja bad_sys_call
	push %ds		# 继续保存硬件未自动保存的用户态寄存器上下文，一直到 ebx 结束
	push %es		# 同时 %ebx,%ecx,%edx 作为系统调用的参数
	push %fs
	pushl %edx
	pushl %ecx		# push %ebx,%ecx,%edx as parameters
	pushl %ebx		# to the system call
	movl $0x10,%edx		# set up ds,es to kernel space，设置 ds、es 为内核数据段选择子
	mov %dx,%ds
	mov %dx,%es
	movl $0x17,%edx		# fs points to local data space，设置 fs 为用户数据段选择子
	mov %dx,%fs
	call _sys_call_table(,%eax,4)	# 调用具体的系统调用函数
	pushl %eax			    # 系统调用返回，保存系统调用返回值
	movl _current,%eax
	cmpl $0,state(%eax)		# state，当前任务状态不是 RUNNING？
	jne reschedule
	cmpl $0,counter(%eax)		# counter，时间片用完？
	je reschedule
ret_from_sys_call:
	movl _current,%eax		# task[0] cannot have signals 	# 当前任务
	cmpl _task,%eax											# 是任务 0 吗
	je 3f													# 是就跳过（task[0] 不能有信号）

	cmpw $0x0f,CS(%esp)		# was old code segment supervisor ?	# iret 帧里的 CS 是 0x0f？
	jne 3f														# 不是用户态上下文就跳过
	cmpw $0x17,OLDSS(%esp)		# was stack segment = 0x17 ?	# 旧 SS 是 0x17？
	jne 3f														# 不是用户栈也跳过

	movl signal(%eax),%ebx		# 待处理信号位图
	movl blocked(%eax),%ecx		# 被阻塞的信号位图
	notl %ecx					# 取反
	andl %ebx,%ecx				# 到“未被阻塞且待处理”的信号
	bsfl %ecx,%ecx				# 找最低位的 1（最优先的信号）
	je 3f						# 没有则跳过

	btrl %ecx,%ebx				# 清除这一位
	movl %ebx,signal(%eax)		# 写回信号位图
	incl %ecx					# 位号从 0 开始 → 信号号从 1 开始
	pushl %ecx					# 把信号号作为参数
	call _do_signal				# 处理信号
	popl %eax					# 清理参数
	# 恢复用户态上下文
3:	popl %eax
	popl %ebx
	popl %ecx
	popl %edx
	pop %fs
	pop %es
	pop %ds
	/* 
	 * iret 执行后，CPU 硬件自动做：
	 * 1. 从当前栈顶弹出 EIP、CS、EFLAGS
	 * 2. 如果弹出的 CS 的 RPL 比当前 CPL 更大，也就是要回到更低特权级（这里是 0→3），就还需要继续弹出 ESP、SS
	 * 3. 权限检查：校验新的 CS/SS 选择子、对应描述符的 DPL/权限，若非法触发 #GP
	 * 4. 由于是降低特权级（回到用户态），不需要换栈，直接用弹出来的用户 SS:ESP
	 * 5. CS 的影子缓存、SS 的影子缓存按新选择子重新装载（0x0F 用户代码段、0x17 用户数据段）
	 */
	iret

.align 2
_coprocessor_error:
	push %ds
	push %es
	push %fs
	pushl %edx
	pushl %ecx
	pushl %ebx
	pushl %eax
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	movl $0x17,%eax
	mov %ax,%fs
	pushl $ret_from_sys_call
	jmp _math_error

.align 2
_device_not_available:
	push %ds
	push %es
	push %fs
	pushl %edx
	pushl %ecx
	pushl %ebx
	pushl %eax
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	movl $0x17,%eax
	mov %ax,%fs
	pushl $ret_from_sys_call
	clts				# clear TS so that we can use math
	movl %cr0,%eax
	testl $0x4,%eax			# EM (math emulation bit)
	je _math_state_restore
	pushl %ebp
	pushl %esi
	pushl %edi
	call _math_emulate
	popl %edi
	popl %esi
	popl %ebp
	ret

.align 2
_timer_interrupt:
	push %ds		# save ds,es and put kernel data space
	push %es		# into them. %fs is used by _system_call
	push %fs
	pushl %edx		# we save %eax,%ecx,%edx as gcc doesn't
	pushl %ecx		# save those across function calls. %ebx
	pushl %ebx		# is saved as we use that in ret_sys_call
	pushl %eax
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	movl $0x17,%eax
	mov %ax,%fs
	incl _jiffies
	movb $0x20,%al		# EOI to interrupt controller #1
	outb %al,$0x20
	movl CS(%esp),%eax
	andl $3,%eax		# %eax is CPL (0 or 3, 0=supervisor)
	pushl %eax
	call _do_timer		# 'do_timer(long CPL)' does everything from
	addl $4,%esp		# task switching to accounting ...
	jmp ret_from_sys_call

/*
 * _sys_execve —— execve 系统调用的汇编入口（sys_call_table[11]）
 *
 * 与 fork 不同，execve 不需要复制进程，而是“原地”把当前进程换成新程序：
 * do_execve 会把内核栈上 iret 帧里的用户 EIP/ESP 改写成新程序的入口和栈，
 * 所以这里要把那个 iret 帧的 EIP 槽位的“地址”交给它修改。
 *
 * 此时内核栈布局（在 _system_call 已压完寄存器后）：
 *   0x00 %eax  0x04 %ebx  0x08 %ecx  0x0C %edx
 *   0x10 %fs   0x14 %es   0x18 %ds
 *   0x1C %eip  ← do_execve 要改写的就是这一格
 *   0x20 %cs   0x24 %eflags  0x28 %oldesp  0x2C %oldss
 *   再往上还有 call _sys_call_table 压的返回地址
 */
.align 2
_sys_execve:
	lea EIP(%esp),%eax		# eax = &(iret 帧里的 EIP 槽位)；do_execve 通过它改写返回现场
	pushl %eax				# 第 1 个参数：unsigned long *eip（指向 iret 帧）
	call _do_execve			# 参数依次为 (eip, tmp, filename, argv, envp)
							# （filename/argv/envp 由 system_call 开头压入 ebx/ecx/edx 得来）
	addl $4,%esp			# 清掉我们为 do_execve 压的那 1 个参数（cdecl）
	ret						# 返回 _system_call，之后 ret_from_sys_call → iret 用新的 eip/esp

.align 2
_sys_fork:
	call _find_empty_process	# 找到空闲的 task[] 槽位，得到 last_pid 和 nr
	testl %eax,%eax				# 检查 eax 是否为负，是则直接 ret
	js 1f
	push %gs					# 补齐 copy_process 的剩下 5 个参数，gs、esi、edi、ebp、eax
	pushl %esi
	pushl %edi
	pushl %ebp
	pushl %eax
	call _copy_process
	addl $20,%esp 				# 清理 _sys_fork 为 call _copy_process 压的 5 个参数，准备返回 _sys_call_table
1:	ret

/*
 * _hd_interrupt —— 硬盘中断入口（IRQ14，向量 0x2E，由 hd_init 用
 * set_intr_gate(0x2E,&hd_interrupt) 注册）
 *
 * 硬盘控制器每完成一个扇区的传输（或一条命令）就发 IRQ14 进来。
 * 这里只做“中转”：取出当前命令对应的回调函数 do_hd 并调用它
 * （recal_intr / read_intr / write_intr，由 hd_out 在发命令时设置）。
 */
_hd_interrupt:
	pushl %eax			# 照例，保存上下文和参数
	pushl %ecx
	pushl %edx
	push %ds
	push %es
	push %fs
	movl $0x10,%eax		# ds/es 切到内核数据段
	mov %ax,%ds
	mov %ax,%es
	movl $0x17,%eax		# fs 指向用户数据空间（约定）
	mov %ax,%fs
	movb $0x20,%al
	outb %al,$0xA0		# 先给从片 8259 发 EOI（IRQ14 在从片上）
	jmp 1f			# 稍作延迟，给端口喘息
1:	jmp 1f
1:	xorl %edx,%edx
	xchgl _do_hd,%edx	# 取出 do_hd 的函数指针（并把它清 0）
	testl %edx,%edx
	jne 1f
	movl $_unexpected_hd_interrupt,%edx	# do_hd 为 NULL：意外中断，用兜底函数
1:	outb %al,$0x20		# 再给主片 8259 发 EOI
	call *%edx		# 调用回调函数（recal_intr/read_intr/write_intr）
	pop %fs
	pop %es
	pop %ds
	popl %edx
	popl %ecx
	popl %eax
	iret

_floppy_interrupt:
	pushl %eax
	pushl %ecx
	pushl %edx
	push %ds
	push %es
	push %fs
	movl $0x10,%eax
	mov %ax,%ds
	mov %ax,%es
	movl $0x17,%eax
	mov %ax,%fs
	movb $0x20,%al
	outb %al,$0x20		# EOI to interrupt controller #1
	xorl %eax,%eax
	xchgl _do_floppy,%eax
	testl %eax,%eax
	jne 1f
	movl $_unexpected_floppy_interrupt,%eax
1:	call *%eax		# "interesting" way of handling intr.
	pop %fs
	pop %es
	pop %ds
	popl %edx
	popl %ecx
	popl %eax
	iret

_parallel_interrupt:
	pushl %eax
	movb $0x20,%al
	outb %al,$0x20
	popl %eax
	iret

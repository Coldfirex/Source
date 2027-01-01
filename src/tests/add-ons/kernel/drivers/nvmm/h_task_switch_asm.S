/*
 * Copyright 2027, Alan Shearer, sakison@gmail.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/* Guest code of h_task_switch.c, runs at 0x3000. Keep in sync with it. */

	.globl	guest_begin, guest_end
	.globl	test_call, test_call_back, test_jmp, test_jmp_back
	.globl	test_double_fault, test_double_fault_insn
	.globl	test_soft_int, test_soft_int_back
	.globl	test_user_int, test_user_int_insn, test_user_call
	.globl	test_call_short, test_call_absent, test_call_data
	.globl	task_return, task_jmp, task_stop, task_user
	.globl	vector10, vector11, vector13, vector65
	.text
	.code32

#define P_CR4		0x6000
#define P_CR3		0x6004
#define P_CR0		0x6008
#define R_VECTOR	0x6010
#define R_MARKER_OLD	0x6014
#define R_MARKER_NEW	0x6018
#define R_CR3		0x601c
#define R_CR0		0x6020
#define R_EFLAGS	0x6024
#define R_ESP		0x6028
#define R_LDT_DATA	0x602c

#define MARKER		0x10000

#define SEL_CODE3	0x1b
#define SEL_DATA3	0x23
#define SEL_TSS_A	0x28
#define SEL_TSS_B	0x30
#define SEL_TSS_SHORT	0x40
#define SEL_TSS_ABSENT	0x48
#define SEL_DATA0	0x10

/* The host stops at this one. */
#define STOP		\
	xorl	%ecx,%ecx;	\
	rdmsr

/*
 * Turn on paging if the test wants it, then fill the registers. The page that
 * CR3 points to is read first: when NVMM itself runs in a KVM guest, turning on
 * PAE paging failed with #GP as long as the guest hadn't touched that page.
 */
#define START		\
	movl	P_CR4,%eax;	\
	movl	%eax,%cr4;	\
	movl	P_CR3,%eax;	\
	movl	%eax,%cr3;	\
	movl	(%eax),%eax;	\
	movl	%cr0,%eax;	\
	orl	P_CR0,%eax;	\
	movl	%eax,%cr0;	\
	jmp	1f;		\
1:				\
	movl	$0xa0000001,%eax;	\
	movl	$0xa0000002,%ecx;	\
	movl	$0xa0000003,%edx;	\
	movl	$0xa0000004,%ebx;	\
	movl	$0xa0000005,%ebp;	\
	movl	$0xa0000006,%esi;	\
	movl	$0xa0000007,%edi

/* What the new task sees. */
#define RECORD		\
	movl	%esp,R_ESP;	\
	pushfl;			\
	popl	R_EFLAGS;	\
	movl	MARKER,%edi;	\
	movl	%edi,R_MARKER_NEW;	\
	movl	%cr3,%edi;	\
	movl	%edi,R_CR3;	\
	movl	%cr0,%edi;	\
	movl	%edi,R_CR0;	\
	movl	%fs:0,%edi;	\
	movl	%edi,R_LDT_DATA

guest_begin:

test_call:
	START
	lcall	$SEL_TSS_B,$0
test_call_back:
	movl	MARKER,%ecx
	movl	%ecx,R_MARKER_OLD
	STOP

test_jmp:
	START
	ljmp	$SEL_TSS_B,$0
test_jmp_back:
	movl	MARKER,%ecx
	movl	%ecx,R_MARKER_OLD
	STOP

	/* Above the IDT limit: #GP, which has no gate: #NP, so a #DF. */
test_double_fault:
	START
test_double_fault_insn:
	int	$0x50
	STOP

test_soft_int:
	START
	int	$8
test_soft_int_back:
	STOP

	/* Go on in ring 3, at the next instruction. IRET clears a ring 0 DS. */
#define TO_RING3		\
	movl	$SEL_DATA3,%eax;	\
	movl	%eax,%ds;	\
	pushl	$SEL_DATA3;	\
	pushl	$0x4800;	\
	pushl	$2;		\
	pushl	$SEL_CODE3;	\
	call	2f;		\
2:	popl	%eax;		\
	addl	$(3f - 2b),%eax;	\
	pushl	%eax;		\
	iretl;			\
3:

test_user_int:
	START
	TO_RING3
test_user_int_insn:
	int	$8

test_user_call:
	START
	TO_RING3
	lcall	$SEL_TSS_B,$0

test_call_short:
	START
	lcall	$SEL_TSS_SHORT,$0
	STOP

test_call_absent:
	START
	lcall	$SEL_TSS_ABSENT,$0
	STOP

test_call_data:
	START
	lcall	$SEL_DATA0,$0
	STOP

	/* The second task. */
task_return:
	RECORD
	iretl
	STOP

task_jmp:
	RECORD
	ljmp	$SEL_TSS_A,$0
	STOP

task_stop:
	RECORD
	STOP

task_user:
	movl	MARKER,%edi
	movl	%edi,R_MARKER_NEW
	int	$65

	/* Interrupt handlers. */
vector10:
	movl	$10,R_VECTOR
	STOP
vector11:
	movl	$11,R_VECTOR
	STOP
vector13:
	movl	$13,R_VECTOR
	STOP
vector65:
	movl	$65,R_VECTOR
	STOP

guest_end:

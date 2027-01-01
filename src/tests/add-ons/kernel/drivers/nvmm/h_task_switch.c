/*
 * Copyright 2027, Alan Shearer, sakison@gmail.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Hardware task switches in a 32-bit guest: far calls and jumps to a TSS, IRET
 * to the previous task, and task gates in the IDT. Runs every test without
 * paging, with 32-bit paging and with PAE. The two tasks have their own page
 * tables, in which MARKER_VA is a different page.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <err.h>
#include <errno.h>

#include <nvmm.h>

#include "h_os.h"

#define MEM_SIZE	0x40000

/* Guest physical addresses. All but MARKER_VA are mapped 1:1. */
#define GDT		0x1000
#define IDT		0x1800
#define TSS_A		0x2000
#define TSS_B		0x2100
#define LDT		0x2200
#define CODE		0x3000
#define STACK_A		0x5000	/* top */
#define STACK_B		0x6000	/* top */
#define DATA		0x6000
#define MARKER_A	0x7000
#define MARKER_B	0x8000
#define LDT_DATA	0x9000
#define MARKER_VA	0x10000
#define TABLES_A	0x20000
#define TABLES_B	0x28000

#define SEL_CODE0	0x08
#define SEL_DATA0	0x10
#define SEL_CODE3	0x1b
#define SEL_DATA3	0x23
#define SEL_TSS_A	0x28
#define SEL_TSS_B	0x30
#define SEL_LDT		0x38
#define SEL_TSS_SHORT	0x40
#define SEL_TSS_ABSENT	0x48
#define SEL_IN_LDT	0x04

#define EFLAGS_NT	0x4000

#define IDT_VECTORS	0x50

/* The start of the DATA page, see h_task_switch_asm.S. */
struct data {
	uint32_t cr4;
	uint32_t cr3;
	uint32_t cr0;
	uint32_t pad;
	uint32_t vector;
	uint32_t marker_old;
	uint32_t marker_new;
	uint32_t new_cr3;
	uint32_t new_cr0;
	uint32_t new_eflags;
	uint32_t new_esp;
	uint32_t ldt_data;
};

struct tss {
	uint32_t link;
	uint32_t esp0, ss0, esp1, ss1, esp2, ss2;
	uint32_t cr3;
	uint32_t eip;
	uint32_t eflags;
	uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
	uint32_t es, cs, ss, ds, fs, gs;
	uint32_t ldt;
	uint32_t iomap;
};

enum paging { PAGING_NONE, PAGING_32BIT, PAGING_PAE, PAGING_COUNT };
static const char *const paging_names[] = { "no paging", "32-bit", "PAE" };

#define CODE_LABEL(name)	extern uint8_t name[]
CODE_LABEL(guest_begin);
CODE_LABEL(guest_end);
CODE_LABEL(test_call);
CODE_LABEL(test_call_back);
CODE_LABEL(test_jmp);
CODE_LABEL(test_jmp_back);
CODE_LABEL(test_double_fault);
CODE_LABEL(test_double_fault_insn);
CODE_LABEL(test_soft_int);
CODE_LABEL(test_soft_int_back);
CODE_LABEL(test_user_int);
CODE_LABEL(test_user_int_insn);
CODE_LABEL(test_user_call);
CODE_LABEL(test_call_short);
CODE_LABEL(test_call_absent);
CODE_LABEL(test_call_data);
CODE_LABEL(task_return);
CODE_LABEL(task_jmp);
CODE_LABEL(task_stop);
CODE_LABEL(task_user);
CODE_LABEL(vector10);
CODE_LABEL(vector11);
CODE_LABEL(vector13);
CODE_LABEL(vector65);

static uint8_t *mem;
static int nfail;

#define PTR(type, gpa)	((type *)(mem + (gpa)))
#define ADDR(label)	((uint32_t)(CODE + ((label) - guest_begin)))

#define CHECK(value, wanted)						\
	do {								\
		uint64_t _v = (value), _w = (wanted);			\
		if (_v != _w) {						\
			printf("    %s: wanted %#jx, got %#jx\n",	\
			    #value, (uintmax_t)_w, (uintmax_t)_v);	\
			nfail++;					\
		}							\
	} while (0)

static void
set_desc(uint32_t table, int sel, uint32_t base, uint32_t limit, uint8_t access,
    uint8_t flags)
{
	*PTR(uint64_t, table + (sel & ~7)) = (limit & 0xFFFF) |
	    ((uint64_t)(base & 0xFFFFFF) << 16) | ((uint64_t)access << 40) |
	    ((uint64_t)((limit >> 16) & 0xF) << 48) | ((uint64_t)flags << 52) |
	    ((uint64_t)(base >> 24) << 56);
}

static void
set_gate(int vector, uint16_t sel, uint32_t offset, uint8_t access)
{
	*PTR(uint64_t, IDT + vector * 8) = (offset & 0xFFFF) |
	    ((uint64_t)sel << 16) | ((uint64_t)access << 40) |
	    ((uint64_t)(offset >> 16) << 48);
}

/* Returns the CR3 value. */
static uint32_t
build_tables(enum paging paging, uint32_t tables, uint32_t marker)
{
	const uint32_t flags = PTE_P | PTE_W | PTE_U;
	uint32_t page, gpa;

	if (paging == PAGING_NONE)
		return 0;

	for (page = 0; page < MEM_SIZE / PAGE_SIZE; page++) {
		gpa = page * PAGE_SIZE;
		if (gpa == MARKER_VA)
			gpa = marker;
		if (paging == PAGING_PAE)
			PTR(uint64_t, tables + 0x2000)[page] = gpa | flags;
		else
			PTR(uint32_t, tables + 0x2000)[page] = gpa | flags;
	}

	if (paging == PAGING_PAE) {
		/* Not at the start of the page, that is allowed with PAE. */
		*PTR(uint64_t, tables + 0x20) = (tables + 0x1000) | PTE_P;
		*PTR(uint64_t, tables + 0x1000) = (tables + 0x2000) | flags;
		return tables + 0x20;
	}
	*PTR(uint32_t, tables + 0x1000) = (tables + 0x2000) | flags;
	return tables + 0x1000;
}

static void
init_seg(struct nvmm_x64_state_seg *seg, int sel, int type, uint32_t base,
    uint32_t limit)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
	seg->attrib.type = type & 0xF;
	seg->attrib.s = (type & 0x10) != 0;
	seg->attrib.p = 1;
	seg->attrib.def = seg->attrib.s;
	seg->attrib.g = seg->attrib.s;
	seg->base = base;
	seg->limit = limit;
}

static void
setup(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu, enum paging paging,
    uint8_t *code, uint8_t *task)
{
	struct nvmm_x64_state *state = vcpu->state;
	struct tss *a = PTR(struct tss, TSS_A), *b = PTR(struct tss, TSS_B);
	struct data *data = PTR(struct data, DATA);
	int i;

	memset(mem, 0, MEM_SIZE);
	memcpy(mem + CODE, guest_begin, guest_end - guest_begin);
	*PTR(uint32_t, MARKER_A) = 0x11111111;
	*PTR(uint32_t, MARKER_B) = 0x22222222;
	*PTR(uint32_t, MARKER_VA) = 0x33333333;
	*PTR(uint32_t, LDT_DATA) = 0x44444444;

	set_desc(GDT, SEL_CODE0, 0, 0xFFFFF, 0x9A, 0xC);
	set_desc(GDT, SEL_DATA0, 0, 0xFFFFF, 0x92, 0xC);
	set_desc(GDT, SEL_CODE3, 0, 0xFFFFF, 0xFA, 0xC);
	set_desc(GDT, SEL_DATA3, 0, 0xFFFFF, 0xF2, 0xC);
	set_desc(GDT, SEL_TSS_A, TSS_A, sizeof(struct tss) - 1, 0x8B, 0);
	set_desc(GDT, SEL_TSS_B, TSS_B, sizeof(struct tss) - 1, 0x89, 0);
	set_desc(GDT, SEL_LDT, LDT, 7, 0x82, 0);
	set_desc(GDT, SEL_TSS_SHORT, TSS_B, sizeof(struct tss) - 2, 0x89, 0);
	set_desc(GDT, SEL_TSS_ABSENT, TSS_B, sizeof(struct tss) - 1, 0x09, 0);
	set_desc(LDT, SEL_IN_LDT, LDT_DATA, 3, 0x92, 0x4);

	set_gate(8, SEL_TSS_B, 0, 0x85);
	set_gate(10, SEL_CODE0, ADDR(vector10), 0x8E);
	set_gate(11, SEL_CODE0, ADDR(vector11), 0x8E);
	set_gate(13, SEL_CODE0, ADDR(vector13), 0x8E);
	set_gate(65, SEL_CODE0, ADDR(vector65), 0xEE);

	data->cr3 = build_tables(paging, TABLES_A, MARKER_A);
	data->cr4 = (paging == PAGING_PAE) ? CR4_PAE : 0;
	data->cr0 = (paging == PAGING_NONE) ? 0 : (CR0_PG | CR0_WP);

	a->esp0 = STACK_A;
	a->ss0 = SEL_DATA0;
	a->cr3 = data->cr3;
	a->iomap = sizeof(struct tss) << 16;

	b->esp0 = STACK_B - 0x100;
	b->ss0 = SEL_DATA0;
	b->cr3 = build_tables(paging, TABLES_B, MARKER_B);
	b->eip = ADDR(task);
	b->eflags = RFLAGS_MBO;
	b->eax = 0xB0000001;
	b->ecx = 0xB0000002;
	b->edx = 0xB0000003;
	b->ebx = 0xB0000004;
	b->esp = STACK_B;
	b->ebp = 0xB0000005;
	b->esi = 0xB0000006;
	b->edi = 0xB0000007;
	b->es = b->ss = b->ds = SEL_DATA0;
	b->cs = SEL_CODE0;
	b->fs = SEL_IN_LDT;
	b->gs = 0;
	b->ldt = SEL_LDT;
	b->iomap = sizeof(struct tss) << 16;

	memset(state, 0, sizeof(*state));
	for (i = NVMM_X64_SEG_ES; i <= NVMM_X64_SEG_GS; i++) {
		init_seg(&state->segs[i], SEL_DATA0, SDT_MEMRWA, 0,
		    0xFFFFFFFF);
	}
	init_seg(&state->segs[NVMM_X64_SEG_CS], SEL_CODE0, SDT_MEMERA, 0,
	    0xFFFFFFFF);
	init_seg(&state->segs[NVMM_X64_SEG_GDT], 0, 0, GDT, 0x4F);
	init_seg(&state->segs[NVMM_X64_SEG_IDT], 0, 0, IDT,
	    IDT_VECTORS * 8 - 1);
	init_seg(&state->segs[NVMM_X64_SEG_TR], SEL_TSS_A, SDT_SYS386BSY,
	    TSS_A, sizeof(struct tss) - 1);
	state->crs[NVMM_X64_CR_CR0] = CR0_PE | CR0_NE;
	state->msrs[NVMM_X64_MSR_PAT] = MSR_PAT_VALUE;
	state->drs[NVMM_X64_DR_DR6] = 0xFFFF0FF0;
	state->drs[NVMM_X64_DR_DR7] = 0x400;
	state->gprs[NVMM_X64_GPR_RFLAGS] = RFLAGS_MBO;
	state->gprs[NVMM_X64_GPR_RIP] = ADDR(code);
	state->gprs[NVMM_X64_GPR_RSP] = STACK_A;

	if (nvmm_vcpu_setstate(mach, vcpu, NVMM_X64_STATE_ALL) == -1)
		err(1, "nvmm_vcpu_setstate");
}

/* Returns the reason of the first exit that isn't NONE. */
static uint64_t
run(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu)
{
	do {
		if (nvmm_vcpu_run(mach, vcpu) == -1)
			err(1, "nvmm_vcpu_run");
	} while (vcpu->exit->reason == NVMM_VCPU_EXIT_NONE);

	if (nvmm_vcpu_getstate(mach, vcpu, NVMM_X64_STATE_ALL) == -1)
		err(1, "nvmm_vcpu_getstate");
	return vcpu->exit->reason;
}

static uint32_t
marker(enum paging paging, uint32_t value)
{
	return (paging == PAGING_NONE) ? 0x33333333 : value;
}

static bool
is_busy(int sel)
{
	return (*PTR(uint8_t, GDT + sel + 5) & 2) != 0;
}

/* What the second task saw when it started. */
static void
check_new_task(enum paging paging, bool nested, uint32_t esp)
{
	struct data *data = PTR(struct data, DATA);

	CHECK(data->marker_new, marker(paging, 0x22222222));
	if (paging != PAGING_NONE)
		CHECK(data->new_cr3, PTR(struct tss, TSS_B)->cr3);
	CHECK(data->new_cr0 & CR0_TS, CR0_TS);
	CHECK(data->new_eflags & EFLAGS_NT, nested ? EFLAGS_NT : 0);
	CHECK(data->new_esp, esp);
	CHECK(data->ldt_data, 0x44444444);
}

/* What the CPU saved about the first task. */
static void
check_saved_task(uint32_t eip)
{
	struct tss *a = PTR(struct tss, TSS_A);

	CHECK(a->eip, eip);
	CHECK(a->eax, 0xA0000001);
	CHECK(a->ecx, 0xA0000002);
	CHECK(a->edx, 0xA0000003);
	CHECK(a->ebx, 0xA0000004);
	CHECK(a->esp, STACK_A);
	CHECK(a->ebp, 0xA0000005);
	CHECK(a->esi, 0xA0000006);
	CHECK(a->edi, 0xA0000007);
	CHECK(a->cs & 0xFFFF, SEL_CODE0);
	CHECK(a->ss & 0xFFFF, SEL_DATA0);
	CHECK(a->ds & 0xFFFF, SEL_DATA0);
}

/* The first task runs again, with its old registers. */
static void
check_back(struct nvmm_vcpu *vcpu, enum paging paging)
{
	struct nvmm_x64_state *state = vcpu->state;

	CHECK(PTR(struct data, DATA)->marker_old, marker(paging, 0x11111111));
	CHECK(state->gprs[NVMM_X64_GPR_RAX], 0xA0000001);
	CHECK(state->gprs[NVMM_X64_GPR_RDX], 0xA0000003);
	CHECK(state->gprs[NVMM_X64_GPR_RBX], 0xA0000004);
	CHECK(state->gprs[NVMM_X64_GPR_RSP], STACK_A);
	CHECK(state->gprs[NVMM_X64_GPR_RBP], 0xA0000005);
	CHECK(state->gprs[NVMM_X64_GPR_RSI], 0xA0000006);
	CHECK(state->gprs[NVMM_X64_GPR_RDI], 0xA0000007);
	CHECK(state->gprs[NVMM_X64_GPR_RFLAGS] & EFLAGS_NT, 0);
	CHECK(state->segs[NVMM_X64_SEG_TR].selector, SEL_TSS_A);
	CHECK(is_busy(SEL_TSS_A), true);
	CHECK(is_busy(SEL_TSS_B), false);
}

/* An interrupt handler got the fault, with the error code on its stack. */
static void
check_fault(struct nvmm_vcpu *vcpu, int vector, uint32_t error)
{
	uint32_t esp = ((struct nvmm_x64_state *)vcpu->state)->
	    gprs[NVMM_X64_GPR_RSP];

	CHECK(PTR(struct data, DATA)->vector, vector);
	CHECK(esp < STACK_A, true);
	if (esp < STACK_A)
		CHECK(*PTR(uint32_t, esp), error);
	CHECK(is_busy(SEL_TSS_A), true);
	CHECK(is_busy(SEL_TSS_B), false);
}

static void
run_tests(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu, enum paging paging)
{
	struct nvmm_x64_state *state = vcpu->state;
	struct tss *b = PTR(struct tss, TSS_B);

	printf("  CALL and IRET\n");
	setup(mach, vcpu, paging, test_call, task_return);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_new_task(paging, true, STACK_B);
	check_saved_task(ADDR(test_call_back));
	check_back(vcpu, paging);
	CHECK(b->link & 0xFFFF, SEL_TSS_A);
	CHECK(b->eflags & EFLAGS_NT, 0);
	CHECK(b->eax, 0xB0000001);
	CHECK(b->edi, 0x44444444);

	printf("  JMP and JMP\n");
	setup(mach, vcpu, paging, test_jmp, task_jmp);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_new_task(paging, false, STACK_B);
	check_saved_task(ADDR(test_jmp_back));
	check_back(vcpu, paging);

	printf("  JMP to a ring 3 task\n");
	setup(mach, vcpu, paging, test_jmp, task_user);
	b->cs = SEL_CODE3;
	b->es = b->ss = b->ds = SEL_DATA3;
	b->fs = 0;
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	CHECK(PTR(struct data, DATA)->vector, 65);
	CHECK(PTR(struct data, DATA)->marker_new, marker(paging, 0x22222222));
	CHECK(state->gprs[NVMM_X64_GPR_RSP], STACK_B - 0x100 - 20);
	CHECK(*PTR(uint32_t, STACK_B - 0x100 - 16) & 0xFFFF, SEL_CODE3);

	printf("  double fault through a task gate\n");
	setup(mach, vcpu, paging, test_double_fault, task_stop);
	set_gate(13, 0, 0, 0);
	*PTR(uint32_t, STACK_B - 4) = 0x55555555;
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_new_task(paging, true, STACK_B - 4);
	check_saved_task(ADDR(test_double_fault_insn));
	CHECK(state->segs[NVMM_X64_SEG_TR].selector, SEL_TSS_B);
	CHECK(is_busy(SEL_TSS_A), true);
	CHECK(is_busy(SEL_TSS_B), true);

	printf("  INT through a task gate\n");
	setup(mach, vcpu, paging, test_soft_int, task_return);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_new_task(paging, true, STACK_B);
	check_saved_task(ADDR(test_soft_int_back));

	printf("  INT in ring 3, the task gate is for ring 0\n");
	setup(mach, vcpu, paging, test_user_int, task_stop);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_fault(vcpu, 13, 8 * 8 + 2);
	CHECK(*PTR(uint32_t, STACK_A - 20), ADDR(test_user_int_insn));
	CHECK(*PTR(uint32_t, STACK_A - 16) & 0xFFFF, SEL_CODE3);

	printf("  CALL in ring 3, the TSS is for ring 0\n");
	setup(mach, vcpu, paging, test_user_call, task_stop);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_fault(vcpu, 13, SEL_TSS_B);

	printf("  TSS too short\n");
	setup(mach, vcpu, paging, test_call_short, task_stop);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_fault(vcpu, 10, SEL_TSS_SHORT);

	printf("  TSS not present\n");
	setup(mach, vcpu, paging, test_call_absent, task_stop);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_fault(vcpu, 11, SEL_TSS_ABSENT);

	printf("  call to a data segment\n");
	setup(mach, vcpu, paging, test_call_data, task_stop);
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_RDMSR);
	check_fault(vcpu, 13, SEL_DATA0);

	printf("  the old TSS is a 16-bit one\n");
	setup(mach, vcpu, paging, test_soft_int, task_stop);
	state->segs[NVMM_X64_SEG_TR].attrib.type = SDT_SYS286BSY;
	if (nvmm_vcpu_setstate(mach, vcpu, NVMM_X64_STATE_SEGS) == -1)
		err(1, "nvmm_vcpu_setstate");
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_SHUTDOWN);
	CHECK(is_busy(SEL_TSS_B), false);

	printf("  new task without a code segment\n");
	setup(mach, vcpu, paging, test_double_fault, task_stop);
	set_gate(13, 0, 0, 0);
	b->cs = 0;
	CHECK(run(mach, vcpu), NVMM_VCPU_EXIT_SHUTDOWN);
}

int
main(void)
{
	struct nvmm_machine mach;
	struct nvmm_vcpu vcpu;
	int paging;

	if (nvmm_init() == -1)
		err(1, "nvmm_init");
	if (nvmm_machine_create(&mach) == -1)
		err(1, "nvmm_machine_create");
	if (nvmm_vcpu_create(&mach, 0, &vcpu) == -1)
		err(1, "nvmm_vcpu_create");

	mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (mem == MAP_FAILED)
		err(1, "mmap");
	if (nvmm_hva_map(&mach, (uintptr_t)mem, MEM_SIZE) == -1)
		err(1, "nvmm_hva_map");
	if (nvmm_gpa_map(&mach, (uintptr_t)mem, 0, MEM_SIZE,
	    PROT_READ | PROT_WRITE | PROT_EXEC) == -1)
		err(1, "nvmm_gpa_map");

	for (paging = 0; paging < PAGING_COUNT; paging++) {
		printf("%s\n", paging_names[paging]);
		run_tests(&mach, &vcpu, paging);
	}

	if (nfail == 0)
		printf("All tests passed.\n");
	else
		printf("*** %d checks failed.\n", nfail);
	return (nfail == 0) ? 0 : 1;
}

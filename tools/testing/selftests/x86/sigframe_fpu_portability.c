// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/ucontext.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <cpuid.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <stddef.h>
#include <setjmp.h>
#include <sys/wait.h>

#include "helpers.h"
#include "xstate.h"

#ifndef FP_XSTATE_MAGIC2_SIZE
#define FP_XSTATE_MAGIC2_SIZE	sizeof(FP_XSTATE_MAGIC2)
#endif

/*
 * This test verifies the FPU portability and consistency of the signal frame.
 *
 * - test_valid_shrunk_xstate_size:
 *   Verifies that the kernel restores state from a frame with xstate_size
 *   shrunk to only include active features.
 *
 * - test_invalid_shrunk_xstate_size:
 *   Verifies that the kernel rejects a frame if xstate_size is too small for
 *   the features enabled in xfeatures.
 *
 * - test_valid_larger_xstate_size:
 *   Verifies that the kernel restores state from a frame with xstate_size
 *   larger than the current task's size, if no unsupported features are active.
 *
 * - test_invalid_larger_xstate_size:
 *   Verifies that the kernel rejects a frame with a larger xstate_size if it
 *   contains unsupported features in the xsave header.
 *
 * - test_valid_larger_xstate_size_amx:
 *   Verifies that the kernel restores state from a frame with AMX state
 *   components which are not enabled for the task, if they are inactive.
 *
 * - test_invalid_larger_xstate_size_amx:
 *   Verifies that the kernel rejects a frame with active AMX tile data if
 *   XTILEDATA is not enabled for the task. XTILEDATA is enabled in XCR0, so
 *   XRSTOR does not fault on it, and only the kernel's own check catches it.
 *
 * - test_restore_larger_xstate_size_amx:
 *   Verifies that the kernel restores active AMX tile data from a frame with
 *   a larger xstate_size if XTILEDATA is enabled for the task.
 */

#define SIGFRAME_XSTATE_HDR_OFFSET	512
#define XSTATE_SSE_ONLY_SIZE	(SIGFRAME_XSTATE_HDR_OFFSET + XSAVE_HDR_SIZE)
#define XFEATURE_MASK_FPSSE	((1 << XFEATURE_FP) | (1 << XFEATURE_SSE))

static uint32_t ymm_offset;
static uint32_t xstate_size_ymm;
static struct xstate_info xtiledata;
static bool amx_permitted;
static pid_t self_pid;

/*
 * Load %ymm0 from @v, invoke SYS_kill to deliver @sig, and store the
 * restored %ymm0 state back into @v within a single inline assembly
 * block so the compiler cannot clobber %xmm0/%ymm0 between steps.
 */
__attribute__((target("avx")))
static void raise_with_ymm0(int sig, uint64_t *v)
{
	register long rax asm("rax") = SYS_kill;
	register long rdi asm("rdi") = self_pid;
	register long rsi asm("rsi") = sig;

	asm volatile ("vmovdqu %0, %%ymm0\n\t"
		      "syscall\n\t"
		      "vmovdqu %%ymm0, %0"
		      : "+m" (*(char (*)[32])v), "+r" (rax)
		      : "r" (rdi), "r" (rsi)
		      : "rcx", "r11", "ymm0", "memory");
}

/*
 * Avoid using printf() in signal handlers as it is not
 * async-signal-safe.
 */
#define SIGNAL_BUF_LEN 1024
static char sig_err_buf[SIGNAL_BUF_LEN];

static void sig_print(const char *msg)
{
	int left = SIGNAL_BUF_LEN - strlen(sig_err_buf) - 1;

	strncat(sig_err_buf, msg, left);
}

static void check_avx_support(void)
{
	uint32_t eax, ebx, ecx, edx;
	struct xstate_info xstate;

	/* Check CPUID.01H:ECX.OSXSAVE[bit 27] before calling xgetbv to avoid #UD */
	__cpuid(1, eax, ebx, ecx, edx);
	if (!(ecx & (1 << 27)))
		ksft_exit_skip("OSXSAVE not enabled by OS\n");

	/* Check XCR0[2] (YMM) is enabled by OS */
	if (!(xgetbv(0) & (1 << XFEATURE_YMM)))
		ksft_exit_skip("AVX (YMM) not enabled in XCR0\n");

	xstate = get_xstate_info(XFEATURE_YMM);
	if (!xstate.size)
		ksft_exit_skip("AVX not supported by hardware\n");

	ymm_offset = xstate.xbuf_offset;
	xstate_size_ymm = xstate.xbuf_offset + xstate.size;
}

#define TEST_YMMH_VAL (0x5656565656565656UL)

static void __handle_shrunk_xstate_size(int sig, siginfo_t *si, void *ucp, bool valid_size)
{
	uint64_t xfeatures, *ymmh_p;
	struct xsave_buffer *xbuf;
	struct _fpx_sw_bytes *sw;
	ucontext_t *uc = ucp;
	void *fp;

	fp = uc->uc_mcontext.fpregs;
	if (!fp) {
		sig_print("fpregs is NULL\n");
		return;
	}

	sw = get_fpx_sw_bytes(fp);
	if (sw->magic1 != FP_XSTATE_MAGIC1) {
		sig_print("magic1 is not valid\n");
		return;
	}

	xbuf = (struct xsave_buffer *)fp;

	/*
	 * Both test cases shrink the frame to contain only AVX (FP + SSE + YMM).
	 * If valid_size is true, set xstate_size to match the enabled features.
	 * If valid_size is false, set xstate_size too small (SSE only), which
	 * the kernel must reject.
	 */
	if (valid_size)
		sw->xstate_size = xstate_size_ymm;
	else
		sw->xstate_size = XSTATE_SSE_ONLY_SIZE;

	xfeatures = get_xstatebv(xbuf);
	xfeatures &= XFEATURE_MASK_FPSSE | (1 << XFEATURE_YMM);
	set_xstatebv(xbuf, xfeatures);
	set_fpx_sw_bytes_features(fp, xfeatures);

	*(uint32_t *)(fp + sw->xstate_size) = FP_XSTATE_MAGIC2;

	if (valid_size) {
		ymmh_p = (uint64_t *)(fp + ymm_offset);
		ymmh_p[0] = TEST_YMMH_VAL;
		ymmh_p[1] = TEST_YMMH_VAL + 1;
	}

	/* clear everything after MAGIC2. */
	if (sw->xstate_size + FP_XSTATE_MAGIC2_SIZE < sw->extended_size)
		memset(fp + sw->xstate_size + FP_XSTATE_MAGIC2_SIZE, 0,
		       sw->extended_size - sw->xstate_size - FP_XSTATE_MAGIC2_SIZE);
}

static void handle_valid_shrunk_xstate_size(int sig, siginfo_t *si, void *ucp)
{
	__handle_shrunk_xstate_size(sig, si, ucp, true);
}

static void handle_invalid_shrunk_xstate_size(int sig, siginfo_t *si, void *ucp)
{
	__handle_shrunk_xstate_size(sig, si, ucp, false);
}

static void run_valid_sigframe_test(void (*handler)(int, siginfo_t *, void *),
				    const char *desc)
{
	uint64_t v[4];

	sig_err_buf[0] = 0;
	sethandler(SIGUSR1, handler, 0);

	v[0] = 0x1111111111111111ULL;
	v[1] = 0x2222222222222222ULL;
	v[2] = 0x3333333333333333ULL;
	v[3] = 0x4444444444444444ULL;
	raise_with_ymm0(SIGUSR1, v);

	if (sig_err_buf[0])
		ksft_test_result_fail("%s\n", sig_err_buf);
	else if (v[2] == TEST_YMMH_VAL && v[3] == (TEST_YMMH_VAL + 1))
		ksft_test_result_pass("%s\n", desc);
	else
		ksft_test_result_fail(
				"Got upper bits: 0x%lx 0x%lx (expected %lx %lx)\n",
			       v[2], v[3], TEST_YMMH_VAL, TEST_YMMH_VAL + 1);

	clearhandler(SIGUSR1);
}

static sigjmp_buf segv_jmpbuf;

static void handle_segv(int sig, siginfo_t *si, void *ucp)
{
	siglongjmp(segv_jmpbuf, 1);
}

static void run_invalid_sigframe_test(void (*handler)(int, siginfo_t *, void *),
				      const char *desc)
{
	uint64_t v[4];

	sig_err_buf[0] = 0;
	sethandler(SIGUSR1, handler, 0);
	sethandler(SIGSEGV, handle_segv, 0);

	if (sigsetjmp(segv_jmpbuf, 1) == 0) {
		v[0] = 0x1111111111111111ULL;
		v[1] = 0x2222222222222222ULL;
		v[2] = 0x3333333333333333ULL;
		v[3] = 0x4444444444444444ULL;
		raise_with_ymm0(SIGUSR1, v);
		sig_print("Invalid frame was NOT rejected\n");
	}

	clearhandler(SIGUSR1);
	clearhandler(SIGSEGV);

	if (sig_err_buf[0])
		ksft_test_result_fail("%s\n", sig_err_buf);
	else
		ksft_test_result_pass("%s\n", desc);
}

static void test_valid_shrunk_xstate_size(void)
{
	run_valid_sigframe_test(handle_valid_shrunk_xstate_size,
				"YMM state restored correctly from shrunk frame");
}

static void test_invalid_shrunk_xstate_size(void)
{
	run_invalid_sigframe_test(handle_invalid_shrunk_xstate_size,
				  "Inconsistent shrunk xstate_size correctly rejected");
}

static char fpu_buffer[16384] __attribute__((aligned(64)));
#define UNSUPPORTED_XFEATURE (1ULL << 62)

static void __handle_larger_xstate_size(int sig, siginfo_t *si, void *ucp, bool valid_xfeatures)
{
	uint64_t *ymmh_p, xfeatures;
	struct xsave_buffer *xbuf;
	struct _fpx_sw_bytes *sw;
	ucontext_t *uc = ucp;
	size_t copy_size;
	void *fp;

	fp = uc->uc_mcontext.fpregs;
	if (!fp) {
		sig_print("fpregs is NULL\n");
		return;
	}

	sw = get_fpx_sw_bytes(fp);
	if (sw->magic1 != FP_XSTATE_MAGIC1) {
		sig_print("magic1 is not valid\n");
		return;
	}

	copy_size = sw->xstate_size;
	if (copy_size + 64 + FP_XSTATE_MAGIC2_SIZE > sizeof(fpu_buffer)) {
		sig_print("fpu_buffer is too small\n");
		return;
	}

	memset(fpu_buffer, 0, sizeof(fpu_buffer));
	memcpy(fpu_buffer, fp, copy_size);

	xbuf = (struct xsave_buffer *)fpu_buffer;
	sw = get_fpx_sw_bytes(fpu_buffer);

	sw->xstate_size += 64;
	sw->extended_size += 64;
	xfeatures = get_fpx_sw_bytes_features(fpu_buffer);
	set_fpx_sw_bytes_features(fpu_buffer, xfeatures | UNSUPPORTED_XFEATURE);

	*(uint32_t *)(fpu_buffer + sw->xstate_size) = FP_XSTATE_MAGIC2;

	if (!valid_xfeatures) {
		xfeatures = get_xstatebv(xbuf);
		set_xstatebv(xbuf, xfeatures | UNSUPPORTED_XFEATURE);
	}

	ymmh_p = (uint64_t *)(fpu_buffer + ymm_offset);
	ymmh_p[0] = TEST_YMMH_VAL;
	ymmh_p[1] = TEST_YMMH_VAL + 1;

	/* Update fpregs to point to the new buffer */
	uc->uc_mcontext.fpregs = (fpregset_t)fpu_buffer;
}

static void handle_valid_larger_xstate_size(int sig, siginfo_t *si, void *ucp)
{
	__handle_larger_xstate_size(sig, si, ucp, true);
}

static void handle_invalid_larger_xstate_size(int sig, siginfo_t *si, void *ucp)
{
	__handle_larger_xstate_size(sig, si, ucp, false);
}

static void test_valid_larger_xstate_size(void)
{
	run_valid_sigframe_test(handle_valid_larger_xstate_size,
				"YMM state restored correctly from larger frame");
}

static void test_invalid_larger_xstate_size(void)
{
	run_invalid_sigframe_test(handle_invalid_larger_xstate_size,
				  "Unsupported feature in larger frame correctly rejected");
}

#ifndef ARCH_GET_XCOMP_SUPP
#define ARCH_GET_XCOMP_SUPP	0x1021
#endif
#ifndef ARCH_REQ_XCOMP_PERM
#define ARCH_REQ_XCOMP_PERM	0x1023
#endif

#define XFEATURE_MASK_XTILECFG	(1ULL << XFEATURE_XTILECFG)
#define XFEATURE_MASK_XTILEDATA	(1ULL << XFEATURE_XTILEDATA)
#define XFEATURE_MASK_XTILE	(XFEATURE_MASK_XTILECFG | XFEATURE_MASK_XTILEDATA)

/*
 * Request permission to use AMX for the process, but never use it, so that
 * XTILEDATA stays disabled (by XFD) for the task, while it is enabled in
 * XCR0.
 */
static void check_amx_support(void)
{
	unsigned long features;

	if (syscall(SYS_arch_prctl, ARCH_GET_XCOMP_SUPP, &features) ||
	    (features & XFEATURE_MASK_XTILE) != XFEATURE_MASK_XTILE)
		return;

	xtiledata = get_xstate_info(XFEATURE_XTILEDATA);
	if (!xtiledata.size || !xtiledata.xbuf_offset)
		return;

	if (syscall(SYS_arch_prctl, ARCH_REQ_XCOMP_PERM, XFEATURE_XTILEDATA))
		return;

	amx_permitted = true;
}

/*
 * Emulate a frame saved on a CPU, or by a task, with AMX enabled: extend the
 * frame to cover XTILECFG and XTILEDATA and add them to xfeatures. The task
 * restoring the frame has not enabled XTILEDATA.
 *
 * If @tiles_active is true, mark XTILEDATA as active in the xsave header.
 * The kernel must reject such a frame instead of silently dropping the tile
 * data. Otherwise, the frame must be restored.
 */
static void __handle_larger_xstate_size_amx(int sig, siginfo_t *si, void *ucp,
					    bool tiles_active)
{
	uint32_t xstate_size, extra_size;
	uint64_t *ymmh_p, xfeatures;
	struct xsave_buffer *xbuf;
	struct _fpx_sw_bytes *sw;
	ucontext_t *uc = ucp;
	void *fp;

	fp = uc->uc_mcontext.fpregs;
	if (!fp) {
		sig_print("fpregs is NULL\n");
		return;
	}

	sw = get_fpx_sw_bytes(fp);
	if (sw->magic1 != FP_XSTATE_MAGIC1) {
		sig_print("magic1 is not valid\n");
		return;
	}

	if (get_fpx_sw_bytes_features(fp) & XFEATURE_MASK_XTILEDATA) {
		sig_print("XTILEDATA is unexpectedly enabled for the task\n");
		return;
	}

	xstate_size = xtiledata.xbuf_offset + xtiledata.size;
	if (sw->xstate_size >= xstate_size ||
	    xstate_size + FP_XSTATE_MAGIC2_SIZE > sizeof(fpu_buffer)) {
		sig_print("unexpected signal frame layout\n");
		return;
	}

	memset(fpu_buffer, 0, sizeof(fpu_buffer));
	memcpy(fpu_buffer, fp, sw->xstate_size);

	xbuf = (struct xsave_buffer *)fpu_buffer;
	sw = get_fpx_sw_bytes(fpu_buffer);

	extra_size = xstate_size - sw->xstate_size;
	sw->xstate_size += extra_size;
	sw->extended_size += extra_size;
	xfeatures = get_fpx_sw_bytes_features(fpu_buffer);
	set_fpx_sw_bytes_features(fpu_buffer, xfeatures | XFEATURE_MASK_XTILE);

	*(uint32_t *)(fpu_buffer + sw->xstate_size) = FP_XSTATE_MAGIC2;

	if (tiles_active) {
		memset(fpu_buffer + xtiledata.xbuf_offset, 0x5a, xtiledata.size);
		xfeatures = get_xstatebv(xbuf);
		set_xstatebv(xbuf, xfeatures | XFEATURE_MASK_XTILEDATA);
	}

	ymmh_p = (uint64_t *)(fpu_buffer + ymm_offset);
	ymmh_p[0] = TEST_YMMH_VAL;
	ymmh_p[1] = TEST_YMMH_VAL + 1;

	/* Update fpregs to point to the new buffer */
	uc->uc_mcontext.fpregs = (fpregset_t)fpu_buffer;
}

static void handle_valid_larger_xstate_size_amx(int sig, siginfo_t *si, void *ucp)
{
	__handle_larger_xstate_size_amx(sig, si, ucp, false);
}

static void handle_invalid_larger_xstate_size_amx(int sig, siginfo_t *si, void *ucp)
{
	__handle_larger_xstate_size_amx(sig, si, ucp, true);
}

static void test_valid_larger_xstate_size_amx(void)
{
	if (!amx_permitted) {
		ksft_test_result_skip("AMX is not available\n");
		return;
	}

	run_valid_sigframe_test(handle_valid_larger_xstate_size_amx,
				"YMM state restored correctly from frame with inactive AMX state");
}

static void test_invalid_larger_xstate_size_amx(void)
{
	if (!amx_permitted) {
		ksft_test_result_skip("AMX is not available\n");
		return;
	}

	run_invalid_sigframe_test(handle_invalid_larger_xstate_size_amx,
				  "Active XTILEDATA not enabled for the task correctly rejected");
}

#define TILE_PATTERN_BEFORE	0x11
#define TILE_PATTERN_FRAME	0x5a

static char tile_buffer[16384] __attribute__((aligned(64)));

/*
 * Extend the frame like the valid larger frame test does and replace the
 * tile data in it, so that the restored tile data can only come from the
 * frame.
 */
static void handle_restore_larger_xstate_size_amx(int sig, siginfo_t *si, void *ucp)
{
	struct xsave_buffer *xbuf = (struct xsave_buffer *)fpu_buffer;

	__handle_larger_xstate_size(sig, si, ucp, true);
	if (sig_err_buf[0])
		return;

	if (!(get_fpx_sw_bytes_features(fpu_buffer) & XFEATURE_MASK_XTILEDATA)) {
		sig_print("XTILEDATA is not enabled for the task\n");
		return;
	}

	memset(fpu_buffer + xtiledata.xbuf_offset, TILE_PATTERN_FRAME, xtiledata.size);
	set_xstatebv(xbuf, get_xstatebv(xbuf) | XFEATURE_MASK_XTILEDATA);
}

static bool tile_data_matches(uint8_t pattern)
{
	uint8_t *tiles = (uint8_t *)tile_buffer + xtiledata.xbuf_offset;
	uint32_t i;

	for (i = 0; i < xtiledata.size; i++) {
		if (tiles[i] != pattern)
			return false;
	}
	return true;
}

static int restore_larger_xstate_size_amx(void)
{
	struct xsave_buffer *xbuf = (struct xsave_buffer *)tile_buffer;
	uint64_t v[4];

	if (xtiledata.xbuf_offset + xtiledata.size > sizeof(tile_buffer)) {
		ksft_print_msg("tile_buffer is too small\n");
		return 1;
	}

	/*
	 * Load tile data. The first XRSTOR of XTILEDATA raises #NM, and the
	 * kernel enables XTILEDATA for the task.
	 */
	memset(tile_buffer, 0, sizeof(tile_buffer));
	set_xstatebv(xbuf, XFEATURE_MASK_XTILEDATA);
	memset(tile_buffer + xtiledata.xbuf_offset, TILE_PATTERN_BEFORE, xtiledata.size);
	/* xrstor() does not tell the compiler that it reads the buffer. */
	asm volatile("" : : : "memory");
	xrstor(xbuf, XFEATURE_MASK_XTILEDATA);

	sig_err_buf[0] = 0;
	sethandler(SIGUSR1, handle_restore_larger_xstate_size_amx, 0);

	v[0] = 0x1111111111111111ULL;
	v[1] = 0x2222222222222222ULL;
	v[2] = 0x3333333333333333ULL;
	v[3] = 0x4444444444444444ULL;
	raise_with_ymm0(SIGUSR1, v);

	memset(tile_buffer, 0, sizeof(tile_buffer));
	xsave(xbuf, XFEATURE_MASK_XTILEDATA);

	clearhandler(SIGUSR1);

	if (sig_err_buf[0]) {
		ksft_print_msg("%s", sig_err_buf);
		return 1;
	}
	if (v[2] != TEST_YMMH_VAL || v[3] != TEST_YMMH_VAL + 1) {
		ksft_print_msg("Got upper bits: 0x%lx 0x%lx (expected %lx %lx)\n",
			       v[2], v[3], TEST_YMMH_VAL, TEST_YMMH_VAL + 1);
		return 1;
	}
	if (!(get_xstatebv(xbuf) & XFEATURE_MASK_XTILEDATA) ||
	    !tile_data_matches(TILE_PATTERN_FRAME)) {
		ksft_print_msg("Tile data was not restored from the frame\n");
		return 1;
	}
	return 0;
}

/*
 * Run in a child process, as enabling XTILEDATA cannot be undone and would
 * change the signal frames of the other tests.
 */
static void test_restore_larger_xstate_size_amx(void)
{
	int status;
	pid_t pid;

	if (!amx_permitted) {
		ksft_test_result_skip("AMX is not available\n");
		return;
	}

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		ksft_exit_fail_msg("fork failed\n");
	if (pid == 0) {
		int ret;

		self_pid = getpid();
		ret = restore_larger_xstate_size_amx();
		fflush(stdout);
		_exit(ret);
	}

	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_msg("waitpid failed\n");

	ksft_test_result(WIFEXITED(status) && WEXITSTATUS(status) == 0,
			 "AMX tile data restored correctly from larger frame\n");
}

int main(void)
{
	ksft_print_header();
	ksft_set_plan(7);

	self_pid = getpid();

	check_avx_support();
	check_amx_support();

	test_valid_shrunk_xstate_size();
	test_invalid_shrunk_xstate_size();
	test_valid_larger_xstate_size();
	test_invalid_larger_xstate_size();
	test_valid_larger_xstate_size_amx();
	test_invalid_larger_xstate_size_amx();
	test_restore_larger_xstate_size_amx();

	ksft_finished();
	return 0;
}

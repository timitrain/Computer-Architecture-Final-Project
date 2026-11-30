/*
 ****************************************************************************
 *  Experiment 4 - Floating-point performance
 *
 *  Built on the Dhrystone port infrastructure (dhry.h macros, AXI Timer,
 *  xil_printf, platform.c). Use this file INSTEAD of dhry_1.c / dhry_2.c.
 *
 *  Precision: SINGLE precision (float) only - no double anywhere, all
 *  constants carry an 'f' suffix. Compile with -Wdouble-promotion to check.
 *
 *  Kernels (each timed separately, repeated REPS times):
 *    1. matmul  - 16x16 matrix multiply            (fadd, fmul)
 *    2. fir     - 16-tap FIR filter, 256 outputs   (fadd, fmul)
 *    3. sqrtdiv - sqrtf and 1/x accumulation       (fsqrt, fdiv, fadd)
 *    4. poly    - degree-7 Horner polynomial       (fadd, fmul)
 *    5. convcmp - int<->float conversion + compare (itof, ftoi, fcmp, fmul)
 *    6. libm    - sinf/cosf (only if -DUSE_LIBM=1) (software library routines)
 ****************************************************************************
 */

#include "dhry.h"
#include <math.h>

void init_platform();
void cleanup_platform();

/* ---------------- Configuration (override with -D) ---------------------- */

#ifndef USE_LIBM
#define USE_LIBM		0
#endif

/* Repetitions per kernel. Keep every kernel's total time below one 32-bit
 * timer wrap (2^32 / clock = ~43 s at 100 MHz). Raise for longer runs. */
#ifndef REPS_MATMUL
#define REPS_MATMUL		200U
#endif
#ifndef REPS_FIR
#define REPS_FIR		200U
#endif
#ifndef REPS_SQRTDIV
#define REPS_SQRTDIV		200U
#endif
#ifndef REPS_POLY
#define REPS_POLY		200U
#endif
#ifndef REPS_CONVCMP
#define REPS_CONVCMP		200U
#endif
#ifndef REPS_LIBM
#define REPS_LIBM		20U
#endif

#define MAT_N			16
#define FIR_TAPS		16
#define FIR_OUT			256
#define SQ_N			512
#define POLY_PTS		512
#define CC_N			1024
#define LIBM_PTS		64

/* Floating-point operations per repetition (add, sub, mul, div, sqrt,
 * convert and compare each count as one operation) */
#define FLOPS_MATMUL		(2U * MAT_N * MAT_N * MAT_N)		/* 8192 */
#define FLOPS_FIR		(2U * FIR_TAPS * FIR_OUT)		/* 8192 */
#define FLOPS_SQRTDIV		(4U * SQ_N)	/* sqrt, add, div, add */
#define FLOPS_POLY		(16U * POLY_PTS)	/* mul + 7*(mul,add) + add */
#define FLOPS_CONVCMP		(4U * CC_N)	/* itof, mul, cmp, ftoi */

/* ---------------- Timer (same as dhry_1.c) ------------------------------ */

static void MB_StartAxiTimer(void)
{
	u32 ControlStatusReg;

	if (Xil_In32(MB_AXITIMER_BASEADDR + MB_AXITIMER_TCSR0_OFFSET) &
			MB_AXITIMER_CSR_ENABLE_TMR_MASK)
	{
		return;
	}
	ControlStatusReg = Xil_In32(MB_AXITIMER_BASEADDR +
								MB_AXITIMER_TCSR0_OFFSET);
	Xil_Out32((MB_AXITIMER_BASEADDR + MB_AXITIMER_TCSR0_OFFSET),
			  (ControlStatusReg | MB_AXITIMER_CSR_ENABLE_TMR_MASK |
			   MB_AXITIMER_CSR_AUTO_RELOAD_MASK));
}

static inline u32 Timer_Read(void)
{
	return Xil_In32(MB_AXITIMER_BASEADDR + MB_AXITIMER_TCR_OFFSET);
}

/* ---------------- Printing helpers (xil_printf: no float, no 64-bit) ---- */

static void u64_to_str(char *buf, u64 v)
{
	char tmp[24];
	int i = 0, j = 0;
	if (v == 0) tmp[i++] = '0';
	while (v) { tmp[i++] = (char)('0' + (u32)(v % 10U)); v /= 10U; }
	while (i) buf[j++] = tmp[--i];
	buf[j] = '\0';
}

static void fixed2_to_str(char *buf, u64 value_x100)
{
	char whole[24];
	u32 frac = (u32)(value_x100 % 100U);
	int k = 0;
	u64_to_str(whole, value_x100 / 100U);
	while (whole[k]) { buf[k] = whole[k]; k++; }
	buf[k++] = '.';
	buf[k++] = (char)('0' + frac / 10U);
	buf[k++] = (char)('0' + frac % 10U);
	buf[k] = '\0';
}

static u32 float_bits(float f)
{
	union { float f; u32 u; } c;
	c.f = f;
	return c.u;
}

/* ---------------- Data (small: fits in local BRAM) ---------------------- */

static float MatA[MAT_N][MAT_N];
static float MatB[MAT_N][MAT_N];
static float MatC[MAT_N][MAT_N];

static float FirX[FIR_OUT + FIR_TAPS];
static float FirH[FIR_TAPS];
static float FirY[FIR_OUT];

static float PolyOut;
static float SqrtOut, DivOut;
static float CcSum;
static int   CcCount;
static int   CcIntSum;
#if USE_LIBM
static float LibmOut;
#endif

/* Read every repetition (value is 0.0f) so the compiler cannot hoist or
 * delete repeated work; costs one volatile load and one add per repetition. */
static volatile float Bias = 0.0f;

/* ---------------- Kernels ----------------------------------------------- */

static void __attribute__((noinline)) k_matmul(float bias)
{
	int i, j, k;
	MatA[0][0] += bias;
	for (i = 0; i < MAT_N; i++)
		for (j = 0; j < MAT_N; j++) {
			float acc = 0.0f;
			for (k = 0; k < MAT_N; k++)
				acc += MatA[i][k] * MatB[k][j];
			MatC[i][j] = acc;
		}
}

static void __attribute__((noinline)) k_fir(float bias)
{
	int n, t;
	FirX[0] += bias;
	for (n = 0; n < FIR_OUT; n++) {
		float acc = 0.0f;
		for (t = 0; t < FIR_TAPS; t++)
			acc += FirH[t] * FirX[n + t];
		FirY[n] = acc;
	}
}

static void __attribute__((noinline)) k_sqrtdiv(float bias)
{
	int i;
	float s = 0.0f, d = 0.0f;
	for (i = 1; i <= SQ_N; i++) {
		float x = (float)i + bias;
		s += sqrtf(x);
		d += 1.0f / x;
	}
	SqrtOut = s;
	DivOut = d;
}

static void __attribute__((noinline)) k_poly(float bias)
{
	/* sin(x) Taylor terms: x - x^3/6 + x^5/120 - x^7/5040, Horner form in x^2
	 * is avoided on purpose: plain degree-7 Horner in x */
	static const float c[8] = {
		0.0f, 1.0f, 0.0f, -0.16666667f, 0.0f, 0.008333334f, 0.0f,
		-0.00019841270f };
	int i, k;
	float sum = 0.0f;
	for (i = 0; i < POLY_PTS; i++) {
		float x = (float)i * 0.001953125f + bias;	/* i / 512 */
		float p = c[7];
		for (k = 6; k >= 0; k--)
			p = p * x + c[k];
		sum += p;
	}
	PolyOut = sum;
}

static void __attribute__((noinline)) k_convcmp(float bias)
{
	int i, cnt = 0, isum = 0;
	float sum = 0.0f;
	for (i = 0; i < CC_N; i++) {
		float f = (float)(i * 3 - 1500) * 0.5f + bias;
		if (f > 10.0f) cnt++;
		isum += (int)f;
		sum += f;
	}
	CcCount = cnt;
	CcIntSum = isum;
	CcSum = sum;
}

#if USE_LIBM
static void __attribute__((noinline)) k_libm(float bias)
{
	int i;
	float acc = 0.0f;
	for (i = 0; i < LIBM_PTS; i++) {
		float x = (float)i * 0.0625f + bias;
		acc += sinf(x) + cosf(x);
	}
	LibmOut = acc;
}
#endif

/* ---------------- Init (untimed) ---------------------------------------- */

static void init_data(void)
{
	int i, j;
	for (i = 0; i < MAT_N; i++)
		for (j = 0; j < MAT_N; j++) {
			MatA[i][j] = (float)((i * MAT_N + j) % 17) * 0.25f + 1.0f;
			MatB[i][j] = (float)((i * 7 + j * 3) % 13) * 0.125f - 0.5f;
		}
	for (i = 0; i < FIR_TAPS; i++)
		FirH[i] = 1.0f / (float)(i + 2);
	for (i = 0; i < FIR_OUT + FIR_TAPS; i++)
		FirX[i] = (float)((i * 37) % 101) * 0.03125f - 1.5f;
}

/* ---------------- Reporting --------------------------------------------- */

static u32 clk_hz, tmr_hz;

/* Results are collected while the kernels run and printed together as one
 * table at the end, so the output is easy to read. */
#define MAX_ROWS	8
struct Row {
	const char *name;
	u32  reps, flops, bits;
	int  rint;
	char total[24], per_rep[24], us[24], mf[24], cpf[24];
};
static struct Row Rows[MAX_ROWS];
static int NumRows;

static void copy_str(char *dst, const char *src)
{
	while ((*dst++ = *src++) != '\0') { }
}

static void report(const char *name, u32 reps, u32 flops_per_rep,
				   u64 counts, u32 result_bits, int result_int)
{
	struct Row *row = &Rows[NumRows++];
	u64 cycles = counts * (u64)clk_hz / (u64)tmr_hz;
	u64 per_rep = cycles / reps;
	u64 us_x100 = per_rep * 100000000ULL / (u64)clk_hz;

	row->name = name;
	row->reps = reps;
	row->flops = flops_per_rep;
	row->bits = result_bits;
	row->rint = result_int;
	u64_to_str(row->total, cycles);
	u64_to_str(row->per_rep, per_rep);
	fixed2_to_str(row->us, us_x100);

	if (flops_per_rep) {
		/* MFLOPS = flops*reps*clk / cycles / 1e6 ; scaled by 100 */
		u64 mf_x100 = ((u64)flops_per_rep * reps * (u64)clk_hz) /
					  (cycles * 10000ULL);
		u64 cpf_x100 = cycles * 100ULL / ((u64)flops_per_rep * reps);
		fixed2_to_str(row->mf, mf_x100);
		fixed2_to_str(row->cpf, cpf_x100);
	} else {
		copy_str(row->mf, "n/a");
		copy_str(row->cpf, "n/a");
	}
	xil_printf("  finished %s\r\n", name);
}

static void print_results(void)
{
	int i;

	xil_printf("\r\n");
	xil_printf("=========================== RESULTS ===========================\r\n");
	xil_printf("CPU clock: %lu Hz   Precision: single (32-bit float)\r\n\r\n",
			   clk_hz);

	xil_printf("%-8s %5s %9s %12s %12s %9s %9s\r\n",
			   "Kernel", "Reps", "FLOP/rep", "Cycles/rep", "Time/rep(us)",
			   "MFLOPS", "Cyc/FLOP");
	xil_printf("%-8s %5s %9s %12s %12s %9s %9s\r\n",
			   "--------", "-----", "---------", "------------",
			   "------------", "---------", "---------");
	for (i = 0; i < NumRows; i++) {
		struct Row *r = &Rows[i];
		xil_printf("%-8s %5lu %9lu %12s %12s %9s %9s\r\n",
				   r->name, r->reps, r->flops, r->per_rep, r->us,
				   r->mf, r->cpf);
	}

	xil_printf("\r\nResult check (must be identical on both cores):\r\n");
	xil_printf("%-8s %10s %12s\r\n", "Kernel", "Bits(hex)", "Int value");
	xil_printf("%-8s %10s %12s\r\n", "--------", "----------", "------------");
	for (i = 0; i < NumRows; i++)
		xil_printf("%-8s   %08lx %12d\r\n", Rows[i].name, Rows[i].bits,
				   Rows[i].rint);

	xil_printf("===============================================================\r\n");
}

#define RUN_KERNEL(name, fn, reps, flops, rbits, rint)			\
	do {								\
		u32 t0_, t1_, r_;					\
		fn(0.0f);	/* untimed warm-up (BRAM: no cache) */		\
		t0_ = Timer_Read();					\
		for (r_ = 0; r_ < (reps); r_++)				\
			fn(Bias);					\
		t1_ = Timer_Read();					\
		report(name, (reps), (flops), (u64)(u32)(t1_ - t0_),	\
			   (rbits), (rint));				\
	} while (0)

int main()
{
	init_platform();

	clk_hz = (u32)CLOCKS_PER_SEC;
	tmr_hz = (u32)COUNTS_PER_SECOND;

	xil_printf("\r\nFloating-point benchmark (Experiment 4)\r\n");
	xil_printf("Precision: single (float, 32-bit)\r\n");
	xil_printf("CPU clock (Hz):   %lu\r\n", clk_hz);
	xil_printf("Timer clock (Hz): %lu\r\n", tmr_hz);
#if defined (__riscv) && defined (__riscv_flen)
	xil_printf("RISC-V __riscv_flen = %d\r\n", (int)__riscv_flen);
#elif defined (__riscv)
	xil_printf("RISC-V: no hardware FP (__riscv_flen undefined)\r\n");
#endif
	xil_printf("\r\nRunning kernels...\r\n");

	init_data();
	MB_StartAxiTimer();

	RUN_KERNEL("matmul", k_matmul, REPS_MATMUL, FLOPS_MATMUL,
			   float_bits(MatC[MAT_N - 1][MAT_N - 1] + MatC[3][5]),
			   (int)MatC[3][5]);
	RUN_KERNEL("fir", k_fir, REPS_FIR, FLOPS_FIR,
			   float_bits(FirY[FIR_OUT - 1] + FirY[17]),
			   (int)FirY[17]);
	RUN_KERNEL("sqrtdiv", k_sqrtdiv, REPS_SQRTDIV, FLOPS_SQRTDIV,
			   float_bits(SqrtOut + DivOut),
			   (int)SqrtOut);
	RUN_KERNEL("poly", k_poly, REPS_POLY, FLOPS_POLY,
			   float_bits(PolyOut),
			   (int)PolyOut);
	RUN_KERNEL("convcmp", k_convcmp, REPS_CONVCMP, FLOPS_CONVCMP,
			   float_bits(CcSum),
			   CcCount + CcIntSum);
#if USE_LIBM
	RUN_KERNEL("libm", k_libm, REPS_LIBM, 0U,
			   float_bits(LibmOut),
			   (int)LibmOut);
#endif

	print_results();

	cleanup_platform();
	return 0;
}
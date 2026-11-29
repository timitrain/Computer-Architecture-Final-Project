/*
 ****************************************************************************
 *  Experiment 3 - Cache and memory-intensive performance: merge sort
 *
 *  Built on the Dhrystone port infrastructure (same dhry.h macros, same AXI Timer based timing, same xil_printf output, same platform.c).
 *  Use this file INSTEAD of dhry_1.c / dhry_2.c (remove those from the build; keep dhry.h and platform.c).
 *
 *  - Top-down merge sort on u32 elements with one auxiliary array, so the working set is 2 * N * 4 bytes.
 *  - Sizes N = 2^MIN_LOG2 ... 2^MAX_LOG2, spanning well below to well above the data cache capacity (set DCACHE_SIZE_BYTES to your cache size).
 *  - Input is generated with a fixed-seed PRNG (untimed), so every run on every core sees identical data. Results are verified (sorted order + permutation check via sum/xor) and a checksum of the sorted data is printed so both cores can be compared.
 *  - Only the sort itself is timed. Small sizes are repeated several times (REPS) and the cycles are accumulated.
 ****************************************************************************
 */

#include "dhry.h"

void init_platform();
void cleanup_platform();

/* ---------------- Configuration (override with -D on the compiler) ------ */

/* Data cache size in bytes: set to what you implemented in the hardware.  */
#ifndef DCACHE_SIZE_BYTES
#define DCACHE_SIZE_BYTES	8192U
#endif

#ifndef MIN_LOG2
#define MIN_LOG2		7		/* 128 elements  (1 KB working set) */
#endif
#ifndef MAX_LOG2
#define MAX_LOG2		18		/* 262144 elem.  (2 MB working set) */
#endif

/* Each size is repeated so that roughly TARGET_ELEMS elements are sorted
 * in total (at least 1 repetition). Keeps small sizes from being noise. */
#ifndef TARGET_ELEMS
#define TARGET_ELEMS		(1U << 16)
#endif

#define RNG_SEED		0x12345678U
#define MAX_N			(1U << MAX_LOG2)

/* Both arrays are static -> .bss -> DDR (see lscript.ld) */
static u32 Data[MAX_N];
static u32 Tmp[MAX_N];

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

/* ---------------- Printing helpers (xil_printf has no 64-bit support) --- */

static void u64_to_str(char *buf, u64 v)
{
	char tmp[24];
	int i = 0, j = 0;
	if (v == 0) tmp[i++] = '0';
	while (v) { tmp[i++] = (char)('0' + (u32)(v % 10U)); v /= 10U; }
	while (i) buf[j++] = tmp[--i];
	buf[j] = '\0';
}

/* prints value_x100 as "whole.xx" */
static void fixed2_to_str(char *buf, u64 value_x100)
{
	char whole[24];
	u32 frac = (u32)(value_x100 % 100U);
	u64_to_str(whole, value_x100 / 100U);
	/* build "whole.ff" */
	{
		int k = 0;
		while (whole[k]) { buf[k] = whole[k]; k++; }
		buf[k++] = '.';
		buf[k++] = (char)('0' + frac / 10U);
		buf[k++] = (char)('0' + frac % 10U);
		buf[k] = '\0';
	}
}

/* ---------------- Input generation, merge sort, verification ------------ */

static u32 rng_state;

static inline u32 rng_next(void)		/* xorshift32 */
{
	u32 x = rng_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

/* Fills Data[0..n-1] with the same pseudo-random sequence every time.
 * Returns sum (via *sum) and xor (via *xr) of the input for permutation check. */
static void generate_input(u32 n, u32 *sum, u32 *xr)
{
	u32 i, s = 0, x = 0;
	rng_state = RNG_SEED;
	for (i = 0; i < n; i++) {
		u32 v = rng_next();
		Data[i] = v;
		s += v;
		x ^= v;
	}
	*sum = s;
	*xr = x;
}

static void merge(u32 *a, u32 *t, u32 lo, u32 mid, u32 hi)
{
	u32 i = lo, j = mid, k = lo;

	while (i < mid && j < hi) {
		if (a[i] <= a[j]) t[k++] = a[i++];
		else              t[k++] = a[j++];
	}
	while (i < mid) t[k++] = a[i++];
	while (j < hi)  t[k++] = a[j++];

	for (k = lo; k < hi; k++)		/* copy back */
		a[k] = t[k];
}

static void merge_sort(u32 *a, u32 *t, u32 lo, u32 hi)	/* sorts [lo, hi) */
{
	u32 mid;
	if (hi - lo < 2) return;
	mid = lo + (hi - lo) / 2;
	merge_sort(a, t, lo, mid);
	merge_sort(a, t, mid, hi);
	merge(a, t, lo, mid, hi);
}

/* Returns 1 if Data[0..n-1] is sorted and is a permutation of the input
 * (checked via sum and xor). Also returns an FNV-1a checksum of the result. */
static int verify(u32 n, u32 in_sum, u32 in_xor, u32 *checksum)
{
	u32 i, s = 0, x = 0, h = 2166136261U;
	int ok = 1;
	for (i = 0; i < n; i++) {
		u32 v = Data[i];
		if (i > 0 && Data[i - 1] > v) ok = 0;
		s += v;
		x ^= v;
		h = (h ^ v) * 16777619U;
	}
	if (s != in_sum || x != in_xor) ok = 0;
	*checksum = h;
	return ok;
}

/* ---------------- Main -------------------------------------------------- */

int main()
{
	u32 log2n, n, reps, r;
	u32 clk_hz, tmr_hz;
	int all_ok = 1;
	char s1[32], s2[32], s3[32], s4[32];

	init_platform();

	clk_hz = (u32)CLOCKS_PER_SEC;
	tmr_hz = (u32)COUNTS_PER_SECOND;

	xil_printf("\r\nMerge sort benchmark (Experiment 3)\r\n");
	xil_printf("CPU clock (Hz):    %lu\r\n", clk_hz);
	xil_printf("Timer clock (Hz):  %lu\r\n", tmr_hz);
	xil_printf("D-cache size (B):  %lu (DCACHE_SIZE_BYTES)\r\n",
			   (u32)DCACHE_SIZE_BYTES);
	xil_printf("Element size (B):  4, working set = 2*N*4 (array + aux)\r\n");
	xil_printf("\r\n");
	xil_printf("CSV,N,footprint_B,footprint_over_cache_x100,reps,"
			   "total_cycles,cycles_per_sort,us_per_sort,checksum,ok\r\n");

	MB_StartAxiTimer();

	/* Untimed warm-up so the first timed size doesn't pay one-off costs */
	{
		u32 a, b, c;
		generate_input(1U << MIN_LOG2, &a, &b);
		merge_sort(Data, Tmp, 0, 1U << MIN_LOG2);
		(void)verify(1U << MIN_LOG2, a, b, &c);
	}

	for (log2n = MIN_LOG2; log2n <= MAX_LOG2; log2n++) {
		u64 total_counts = 0;
		u64 total_cycles, cycles_per_sort, us_x100;
		u64 footprint, ratio_x100;
		u32 checksum = 0, in_sum, in_xor;
		int ok = 1;

		n = 1U << log2n;
		footprint = (u64)n * 4U * 2U;
		ratio_x100 = footprint * 100U / DCACHE_SIZE_BYTES;

		reps = TARGET_ELEMS / n;
		if (reps < 1) reps = 1;

		for (r = 0; r < reps; r++) {
			u32 t0, t1;

			generate_input(n, &in_sum, &in_xor);	/* untimed */

			t0 = Timer_Read();
			merge_sort(Data, Tmp, 0, n);
			t1 = Timer_Read();

			/* 32-bit timer: unsigned subtraction handles one wrap.
			 * A single sort must take less than one timer wrap. */
			total_counts += (u32)(t1 - t0);

			if (!verify(n, in_sum, in_xor, &checksum))	/* untimed */
				ok = 0;
		}

		/* counts -> CPU cycles (identical if timer runs on CPU clock) */
		total_cycles = total_counts * (u64)clk_hz / (u64)tmr_hz;
		cycles_per_sort = total_cycles / reps;
		us_x100 = cycles_per_sort * 100000000ULL / (u64)clk_hz;

		if (!ok) all_ok = 0;

		u64_to_str(s1, total_cycles);
		u64_to_str(s2, cycles_per_sort);
		fixed2_to_str(s3, us_x100);
		fixed2_to_str(s4, ratio_x100);

		xil_printf("N=%7lu  footprint=%8lu B (%s x cache)  reps=%lu\r\n",
				   n, (u32)footprint, s4, reps);
		xil_printf("   cycles/sort=%s  time/sort=%s us  checksum=%08lx  %s\r\n",
				   s2, s3, checksum, ok ? "OK" : "FAILED");
		xil_printf("CSV,%lu,%lu,%s,%lu,%s,%s,%s,%08lx,%d\r\n",
				   n, (u32)footprint, s4, reps, s1, s2, s3, checksum, ok);
	}

	xil_printf("\r\n%s\r\n", all_ok ?
			   "All sizes sorted and verified correctly." :
			   "ERROR: verification failed for at least one size.");

	cleanup_platform();
	return 0;
}
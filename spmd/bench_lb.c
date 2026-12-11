/*
 * bench_lb.c (v2) - artificial load-balancing benchmark for torc_lite.
 *
 * SPMD structure (the one intended for DistPCA):
 *   node 0 main : one driver task per MPI process (queue = node), waitall2.
 *   driver      : per pass, create tasks for its own blocks, torc_waitall2()
 *                 (cluster-wide), then MPI_Allreduce of the per-process Y.
 *   task        : a contiguous range of BPT blocks. For each block b:
 *                 generate A_b (M x W) from b, Z = A_b^T Q, Y += A_b Z.
 *
 * NOT DistPCA: blocks are generated, not read; no decode, no QR, no eig.
 * Block generation is OpenMP-parallel when compiled with -fopenmp
 * (thread count from OMP_NUM_THREADS); without it, it is serial.
 * Requires TORC_WORKERS=1 (one torc worker per process; BLAS may be threaded).
 *
 * Environment:
 *   LB=0|1          work stealing off/on (default 1)
 *   NB=<int>        blocks per process per pass (default 32)
 *   BPT=<int>       blocks per task (default 1); last task takes the remainder
 *   M, W, K         rows, block width, number of RHS (default 4000, 500, 8)
 *   PASSES=<int>    timed passes after one warm-up pass (default 5)
 *   SLOW_RANK=<r>   process whose tasks are slowed down (default -1, none)
 *   SLOW_FACTOR=<f> on SLOW_RANK every block costs f times as much
 *                   (whole block, generation included) (default 1)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <torc.h>
#include <cblas.h>
#ifdef _OPENMP
#include <omp.h>
#endif

static int M = 4000, W = 500, K = 8, NB = 32, BPT = 1, PASSES = 5;
static int LB = 1, SLOW_RANK = -1, SLOW_FACTOR = 1;

/* Process-global state. Safe only because TORC_WORKERS=1 (checked in main):
 * tasks on one process never run concurrently. */
static double *Q;      /* M x K, same on every process */
static double *Y;      /* M x K, per-process partial sum */
static double *Ytot;   /* M x K, reduced */
static double *Ablk;   /* M x W block (column-major) */
static double *Z;      /* W x K */
static double *Xtmp;   /* M x K, sink for the extra (discarded) slowdown work */

static int tasks_foreign, blocks_foreign;  /* executed here, owned elsewhere */
static double busy_local;                  /* seconds inside tasks */
static double gen_local, gemm_local;       /* split of busy_local */
static MPI_Comm comm;

static int env_int(const char *name, int def, int minval)
{
    char *s = getenv(name);
    int v = (s != NULL) ? atoi(s) : def;
    return (v < minval) ? minval : v;
}

/* Deterministic block generator: same data on whichever process runs it.
 * Stand-in for DistPCA's decode + standardize, which is OpenMP-parallel.
 * Parallel over columns when compiled with OpenMP; each entry depends only
 * on (b, i, j), so the data are identical for any thread count. */
static void gen_block(int b, double *A)
{
    int i, j;
#ifdef _OPENMP
#pragma omp parallel for private(i) schedule(static)
#endif
    for (j = 0; j < W; j++)
        for (i = 0; i < M; i++) {
            unsigned long x = (unsigned long)b * 1000003UL
                            + (unsigned long)j * 7919UL
                            + (unsigned long)i * 104729UL + 12345UL;
            x = x * 6364136223846793005UL + 1442695040888963407UL;
            A[(size_t)j * M + i] = ((double)(x >> 11) / 9007199254740992.0) - 0.5;
        }
}

/* One block: generate, then Z = A^T Q and out (+)= A Z. */
static void do_block(int b, double *out, double beta)
{
    double t0 = torc_gettime(), t1;
    gen_block(b, Ablk);
    t1 = torc_gettime();
    gen_local += t1 - t0;
    cblas_dgemm(CblasColMajor, CblasTrans, CblasNoTrans, W, K, M,
                1.0, Ablk, M, Q, M, 0.0, Z, W);
    cblas_dgemm(CblasColMajor, CblasNoTrans, CblasNoTrans, M, K, W,
                1.0, Ablk, M, Z, W, beta, out, M);
    gemm_local += torc_gettime() - t1;
}

void range_task(int *pb0, int *pnb, int *powner)
{
    int b0 = *pb0, nb = *pnb, owner = *powner, me = torc_node_id();
    int b, rep;
    double t0 = torc_gettime();

    for (b = b0; b < b0 + nb; b++) {
        do_block(b, Y, 1.0);
        /* Emulated slow process: repeat the whole block, discard the result. */
        if (me == SLOW_RANK)
            for (rep = 1; rep < SLOW_FACTOR; rep++)
                do_block(b, Xtmp, 0.0);
    }

    busy_local += torc_gettime() - t0;
    if (owner != me) { tasks_foreign++; blocks_foreign += nb; }
}

void driver(void)
{
    int me = torc_node_id(), np = torc_num_nodes();
    int pass, b, i, ntasks, total_passes = PASSES + 1;   /* pass 0 = warm-up */
    double t0, my_time, max_time, busy_tot, gen_tot, gemm_tot, cs, cs_min, cs_max, cs_ref = 0.0;
    int stolen_tasks, stolen_blocks, ok = 1;

    MPI_Comm_dup(MPI_COMM_WORLD, &comm);
    Q    = malloc(sizeof(double) * M * K);
    Y    = malloc(sizeof(double) * M * K);
    Ytot = malloc(sizeof(double) * M * K);
    Ablk = malloc(sizeof(double) * (size_t)M * W);
    Z    = malloc(sizeof(double) * W * K);
    Xtmp = malloc(sizeof(double) * M * K);
    for (i = 0; i < M * K; i++) Q[i] = 1.0 / (1.0 + i % 17);

    ntasks = (NB + BPT - 1) / BPT;
    if (me == 0) {
#ifdef _OPENMP
        printf("openmp: %d threads for block generation\n", omp_get_max_threads());
#else
        printf("openmp: not compiled in, block generation is serial\n");
#endif
        printf("config: np=%d LB=%d NB=%d BPT=%d tasks/proc=%d M=%d W=%d K=%d PASSES=%d SLOW_RANK=%d SLOW_FACTOR=%d\n",
               np, LB, NB, BPT, ntasks, M, W, K, PASSES, SLOW_RANK, SLOW_FACTOR);
    }

    for (pass = 0; pass < total_passes; pass++) {
        memset(Y, 0, sizeof(double) * M * K);
        tasks_foreign = blocks_foreign = 0;
        busy_local = gen_local = gemm_local = 0.0;

        MPI_Barrier(comm);
        t0 = torc_gettime();

        /* Re-arm stealing locally every pass: the runtime clears this
         * process's flag after a failed steal sweep, and a victim serves
         * steal requests regardless of its own flag, so no broadcast
         * (torc_enable_stealing) is needed. */
        if (LB) torc_i_enable_stealing();

        for (b = 0; b < NB; b += BPT) {
            int gb0 = me * NB + b;                      /* global block index */
            int nb  = (b + BPT <= NB) ? BPT : NB - b;
            torc_create(me, (void *)range_task, 3,
                        1, MPI_INT, CALL_BY_COP,
                        1, MPI_INT, CALL_BY_COP,
                        1, MPI_INT, CALL_BY_COP,
                        &gb0, &nb, &me);
        }

        torc_waitall2();                                /* cluster-wide */
        MPI_Allreduce(Y, Ytot, M * K, MPI_DOUBLE, MPI_SUM, comm);
        my_time = torc_gettime() - t0;

        /* Checks: every process holds the same Ytot (up to rounding), and the
         * result is the same in every pass (Q is fixed, so Ytot must be). */
        cs = 0.0;
        for (i = 0; i < M * K; i++) cs += Ytot[i] * (double)((i % 13) + 1);
        MPI_Allreduce(&cs, &cs_min, 1, MPI_DOUBLE, MPI_MIN, comm);
        MPI_Allreduce(&cs, &cs_max, 1, MPI_DOUBLE, MPI_MAX, comm);
        if (pass == 0) cs_ref = cs;
        if (fabs(cs_max - cs_min) > 1e-12 * fabs(cs_ref) ||
            fabs(cs - cs_ref)     > 1e-12 * fabs(cs_ref)) ok = 0;

        MPI_Reduce(&my_time, &max_time, 1, MPI_DOUBLE, MPI_MAX, 0, comm);
        MPI_Reduce(&busy_local, &busy_tot, 1, MPI_DOUBLE, MPI_SUM, 0, comm);
        MPI_Reduce(&gen_local, &gen_tot, 1, MPI_DOUBLE, MPI_SUM, 0, comm);
        MPI_Reduce(&gemm_local, &gemm_tot, 1, MPI_DOUBLE, MPI_SUM, 0, comm);
        MPI_Reduce(&tasks_foreign, &stolen_tasks, 1, MPI_INT, MPI_SUM, 0, comm);
        MPI_Reduce(&blocks_foreign, &stolen_blocks, 1, MPI_INT, MPI_SUM, 0, comm);

        if (me == 0 && pass > 0)
            printf("pass %d: time=%.4f s  busy_total=%.4f s (gen %.4f, gemm %.4f)  idle_frac=%.3f  "
                   "stolen_tasks=%d stolen_blocks=%d  checksum=%.15e\n",
                   pass, max_time, busy_tot, gen_tot, gemm_tot,
                   1.0 - busy_tot / (np * max_time),
                   stolen_tasks, stolen_blocks, cs);
    }

    if (me == 0) printf("check: %s\n", ok ? "OK (results identical across processes and passes, rel. tol 1e-12)" : "FAILED");
    fflush(stdout);

    torc_i_disable_stealing();
    MPI_Comm_free(&comm);
    free(Q); free(Y); free(Ytot); free(Ablk); free(Z); free(Xtmp);
}

int main(int argc, char *argv[])
{
    int r, n;

    LB          = env_int("LB", 1, 0);
    NB          = env_int("NB", 32, 1);
    BPT         = env_int("BPT", 1, 1);
    M           = env_int("M", 4000, 1);
    W           = env_int("W", 500, 1);
    K           = env_int("K", 8, 1);
    PASSES      = env_int("PASSES", 5, 1);
    SLOW_RANK   = env_int("SLOW_RANK", -1, -1);
    SLOW_FACTOR = env_int("SLOW_FACTOR", 1, 1);

    /* Same registration order on every process. */
    torc_register_task((void *)range_task);
    torc_register_task((void *)driver);

    r = torc_init(argc, argv, MODE_MS);    /* only node 0 returns 0 */
    if (r) return 0;

    if (torc_i_num_workers() != 1) {
        fprintf(stderr, "bench_lb: requires TORC_WORKERS=1 (got %d)\n", torc_i_num_workers());
        MPI_Abort(MPI_COMM_WORLD, 1);
    }

    torc_disable_stealing();               /* drivers must not be stolen */

    /* With one worker per process, the global worker id of process n is n. */
    for (n = 0; n < torc_num_nodes(); n++)
        torc_create(n, (void *)driver, 0);

    torc_waitall2();
    torc_finalize();
    return 0;
}

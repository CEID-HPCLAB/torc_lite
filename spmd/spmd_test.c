/*
 * spmd_test.c - skeleton of the SPMD DistPCA driver on torc_lite.
 *
 * Structure:
 *   node 0 main: create one driver task per rank (queue = rank), waitall2.
 *   driver (per rank): barrier, enable stealing, then per pass:
 *       create NB block tasks on own worker, waitall2 (cluster-wide),
 *       MPI_Allreduce of the per-rank buffer, check the result.
 *   block task: sleeps briefly (to make stealing visible), adds
 *       (owner+1)*(b+1) to the executing rank's buffer.
 *
 * Expected reduced value per entry after a pass:
 *       sum over owners r of (r+1) * sum over b of (b+1)
 *     = (np*(np+1)/2) * NB*(NB+1)/2
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <torc.h>

#define M      4      /* length of the reduced vector */
#define NB     64     /* block tasks per rank per pass */
#define PASSES 3      /* power-like passes */

/* One worker per process: tasks on a process run one at a time,
 * so a process-global buffer needs no synchronization. */
static double buf[M];
static double total[M];
static int executed_local = 0;    /* blocks executed on this rank */
static int executed_foreign = 0;  /* blocks executed here, owned elsewhere */
static MPI_Comm comm;

void block_task(int *pb, int *powner)
{
    int b = *pb, owner = *powner;
    int i;

    usleep(2000);                         /* stand-in for read + GEMM cost */

    for (i = 0; i < M; i++)
        buf[i] += (double)(owner + 1) * (double)(b + 1);

    executed_local++;
    if (owner != torc_worker_id())
        executed_foreign++;
}

void driver(void)
{
    int me = torc_worker_id();            /* == rank, TORC_WORKERS=1 */
    int np = torc_num_workers();
    int pass, b, i, ok;
    double expected;

    MPI_Comm_dup(MPI_COMM_WORLD, &comm);

    /* All drivers exist before any of them enables stealing. */
    MPI_Barrier(comm);
    torc_enable_stealing();

    expected = (double)(np * (np + 1) / 2) * (double)(NB * (NB + 1) / 2);

    for (pass = 0; pass < PASSES; pass++) {
        memset(buf, 0, sizeof(buf));
        executed_local = 0;
        executed_foreign = 0;

        for (b = 0; b < NB; b++) {
            int owner = me;
            torc_create(me, (void *)block_task, 2,
                        1, MPI_INT, CALL_BY_COP,
                        1, MPI_INT, CALL_BY_COP,
                        &b, &owner);
        }

        torc_waitall2();                  /* all tasks, cluster-wide */

        MPI_Allreduce(buf, total, M, MPI_DOUBLE, MPI_SUM, comm);

        ok = 1;
        for (i = 0; i < M; i++)
            if (total[i] != expected) ok = 0;

        printf("[rank %d] pass %d: executed=%d foreign=%d total[0]=%.1f expected=%.1f %s\n",
               me, pass, executed_local, executed_foreign,
               total[0], expected, ok ? "OK" : "MISMATCH");
        fflush(stdout);
    }

    torc_disable_stealing();
    MPI_Comm_free(&comm);
}

int main(int argc, char *argv[])
{
    int r, i;

    torc_register_task((void *)block_task);
    torc_register_task((void *)driver);

    r = torc_init(argc, argv, MODE_MS);
    if (r) {
        printf("torc_init returned %d\n", r);
        return 0;
    }

    torc_disable_stealing();              /* drivers must stay pinned */

    for (i = 0; i < torc_num_workers(); i++)
        torc_create(i, (void *)driver, 0);

    torc_waitall2();
    torc_finalize();
    return 0;
}

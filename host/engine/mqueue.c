/* POSIX message queues (mq_open & co., EABI 274-279) inside the engine: LeapFrog's Brio (the Didj)
   passes its events through them (CEventManagerImpl). Guest threads are host threads of one
   process, so a queue is a mutex-guarded ring here, on every host (Windows has no mq). A queue
   descriptor is a synthetic guest fd, MQFD_BASE.. (between FAKESOCK_FD and ME_FD_RESERVE_BASE). */
#include "engine.h"
#include "hostabi.h"
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>

#define MQFD_BASE 1001
#define MQFD_N    32
#define MQ_NAMES  32

struct mq_msg { uint32_t prio, len; uint8_t *data; };
struct mq_q {
    char name[256];
    int refs, unlinked;
    uint32_t maxmsg, msgsize, flags_unused;
    struct mq_msg *msgs; uint32_t count;
    pthread_cond_t cv;
};
static struct mq_q *g_q[MQ_NAMES];
static struct { struct mq_q *q; int flags; } g_fd[MQFD_N];
static pthread_mutex_t g_mq_lock = PTHREAD_MUTEX_INITIALIZER;

#define MQ_ERR(e) (-(long)linux_errno(e))
#define GO_NONBLOCK 04000   /* guest O_NONBLOCK (ARM) */

/* Teardown: wake every thread waiting in mq_timedsend/receive, which then sees g_exit and
   returns. A Didj thread waiting for a Brio event otherwise kept retro_unload_game waiting. */
void me_mq_wake_all(void) {
    pthread_mutex_lock(&g_mq_lock);
    for (int i = 0; i < MQ_NAMES; i++) if (g_q[i]) pthread_cond_broadcast(&g_q[i]->cv);
    for (int i = 0; i < MQFD_N; i++) if (g_fd[i].q) pthread_cond_broadcast(&g_fd[i].q->cv);
    pthread_mutex_unlock(&g_mq_lock);
}

int me_mq_is_fd(int fd) {
    int i = fd - MQFD_BASE;
    return i >= 0 && i < MQFD_N && g_fd[i].q;
}

static void q_release(struct mq_q *q) {
    if (--q->refs > 0 || !q->unlinked) return;
    for (int i = 0; i < MQ_NAMES; i++) if (g_q[i] == q) g_q[i] = NULL;
    for (uint32_t k = 0; k < q->count; k++) free(q->msgs[k].data);
    free(q->msgs); pthread_cond_destroy(&q->cv); free(q);
}

int me_mq_close(int fd) {
    if (!me_mq_is_fd(fd)) return 0;
    pthread_mutex_lock(&g_mq_lock);
    int i = fd - MQFD_BASE;
    struct mq_q *q = g_fd[i].q; g_fd[i].q = NULL;
    pthread_cond_broadcast(&q->cv);   /* a waiter on this descriptor gives up (EBADF) */
    q_release(q);
    pthread_mutex_unlock(&g_mq_lock);
    return 1;
}

/* an absolute guest timeout (struct timespec, 32-bit) -> the host CLOCK_REALTIME deadline, as
   the futex path does (the guest clock may run at another rate) */
static void guest_abs_to_host(uint32_t gts, struct timespec *out) {
    uint32_t gt[2] = { 0, 0 }; uc_mem_read(g_uc, gts, gt, 8);
    long long rel_ns = (long long)gt[0] * 1000000000LL + gt[1] - (long long)(guest_now() * 1e9);
    if (rel_ns < 0) rel_ns = 0;
    rel_ns = (long long)((double)rel_ns / guest_clock_rate());
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
    long long t = (long long)now.tv_sec * 1000000000LL + now.tv_nsec + rel_ns;
    out->tv_sec = (time_t)(t / 1000000000LL); out->tv_nsec = (long)(t % 1000000000LL);
}

long me_mq_syscall(int nr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    switch (nr) {
    case 274: { /* mq_open(name, oflag, mode, attr) */
        char name[256]; read_cstr(a0, name, sizeof name);
        const char *n = name[0] == '/' ? name + 1 : name;
        int creat = (a1 & 0100) != 0, excl = (a1 & 0200) != 0;
        pthread_mutex_lock(&g_mq_lock);
        struct mq_q *q = NULL; int i;
        for (i = 0; i < MQ_NAMES; i++) if (g_q[i] && !g_q[i]->unlinked && !strcmp(g_q[i]->name, n)) { q = g_q[i]; break; }
        if (q && creat && excl) { pthread_mutex_unlock(&g_mq_lock); return MQ_ERR(EEXIST); }
        if (!q) {
            if (!creat) { pthread_mutex_unlock(&g_mq_lock); return MQ_ERR(ENOENT); }
            for (i = 0; i < MQ_NAMES && g_q[i]; i++) ;
            if (i == MQ_NAMES) { pthread_mutex_unlock(&g_mq_lock); return MQ_ERR(ENOSPC); }
            q = calloc(1, sizeof *q);
            snprintf(q->name, sizeof q->name, "%s", n);
            q->maxmsg = 10; q->msgsize = 8192;
            if (a3) { uint32_t at[4] = { 0 }; uc_mem_read(g_uc, a3, at, 16);   /* flags, maxmsg, msgsize, curmsgs */
                      if (at[1]) q->maxmsg = at[1]; if (at[2]) q->msgsize = at[2]; }
            q->msgs = calloc(q->maxmsg, sizeof *q->msgs);
            pthread_cond_init(&q->cv, NULL);
            g_q[i] = q;
        }
        int f;
        for (f = 0; f < MQFD_N && g_fd[f].q; f++) ;
        if (f == MQFD_N) { pthread_mutex_unlock(&g_mq_lock); return MQ_ERR(EMFILE); }
        q->refs++; g_fd[f].q = q; g_fd[f].flags = (int)a1;
        pthread_mutex_unlock(&g_mq_lock);
        return MQFD_BASE + f;
    }
    case 275: { /* mq_unlink(name) */
        char name[256]; read_cstr(a0, name, sizeof name);
        const char *n = name[0] == '/' ? name + 1 : name;
        pthread_mutex_lock(&g_mq_lock);
        for (int i = 0; i < MQ_NAMES; i++)
            if (g_q[i] && !g_q[i]->unlinked && !strcmp(g_q[i]->name, n)) {
                struct mq_q *q = g_q[i]; q->unlinked = 1; q->refs++; q_release(q);
                pthread_mutex_unlock(&g_mq_lock); return 0;
            }
        pthread_mutex_unlock(&g_mq_lock);
        return MQ_ERR(ENOENT);
    }
    case 276:   /* mq_timedsend(fd, msg, len, prio, abs_timeout) */
    case 277: { /* mq_timedreceive(fd, buf, len, *prio, abs_timeout) */
        if (!me_mq_is_fd((int)a0)) return MQ_ERR(EBADF);
        int fi = (int)a0 - MQFD_BASE;
        struct timespec dl; int have = 0;
        if (a4) { guest_abs_to_host(a4, &dl); have = 1; }
        uint8_t *tmp = NULL;
        if (nr == 276) { tmp = malloc(a2 ? a2 : 1); if (a2) uc_mem_read(g_uc, a1, tmp, a2); }
        BIGLOCK_UNLOCK();   /* other guest threads run while this one waits */
        pthread_mutex_lock(&g_mq_lock);
        struct mq_q *q = g_fd[fi].q; long r = 0;
        if (!q) { r = MQ_ERR(EBADF); goto out; }
        q->refs++;
        if (nr == 276 && a2 > q->msgsize) { r = MQ_ERR(EMSGSIZE); goto rel; }
        if (nr == 277 && a2 < q->msgsize) { r = MQ_ERR(EMSGSIZE); goto rel; }
        for (;;) {
            int ready = nr == 276 ? q->count < q->maxmsg : q->count > 0;
            if (ready) break;
            if (g_fd[fi].flags & GO_NONBLOCK) { r = MQ_ERR(EAGAIN); goto rel; }
            if (g_exit || g_shutdown) { r = MQ_ERR(EINTR); goto rel; }
            int e = have ? pthread_cond_timedwait(&q->cv, &g_mq_lock, &dl) : pthread_cond_wait(&q->cv, &g_mq_lock);
            if (e == ETIMEDOUT) { r = MQ_ERR(ETIMEDOUT); goto rel; }
            if (g_fd[fi].q != q) { r = MQ_ERR(EBADF); goto rel; }
        }
        if (nr == 276) {   /* by priority, FIFO within one */
            uint32_t k = q->count;
            while (k > 0 && q->msgs[k - 1].prio < a3) { q->msgs[k] = q->msgs[k - 1]; k--; }
            q->msgs[k].prio = a3; q->msgs[k].len = a2; q->msgs[k].data = tmp; tmp = NULL;
            q->count++;
        } else {
            struct mq_msg m = q->msgs[0];
            memmove(q->msgs, q->msgs + 1, (q->count - 1) * sizeof *q->msgs);
            q->count--;
            pthread_mutex_unlock(&g_mq_lock);
            BIGLOCK_LOCK();
            if (m.len) uc_mem_write(g_uc, a1, m.data, m.len);
            if (a3) uc_mem_write(g_uc, a3, &m.prio, 4);
            free(m.data);
            pthread_mutex_lock(&g_mq_lock);
            r = (long)m.len;
            pthread_cond_broadcast(&q->cv);
            q_release(q);
            pthread_mutex_unlock(&g_mq_lock);
            return r;
        }
        pthread_cond_broadcast(&q->cv);
    rel:
        q_release(q);
    out:
        pthread_mutex_unlock(&g_mq_lock);
        BIGLOCK_LOCK();
        free(tmp);
        return r;
    }
    case 278:   /* mq_notify: no signal delivery for queues */
        return me_mq_is_fd((int)a0) ? 0 : MQ_ERR(EBADF);
    case 279: { /* mq_getsetattr(fd, new, old) */
        if (!me_mq_is_fd((int)a0)) return MQ_ERR(EBADF);
        int fi = (int)a0 - MQFD_BASE;
        pthread_mutex_lock(&g_mq_lock);
        struct mq_q *q = g_fd[fi].q;
        uint32_t at[4] = { (uint32_t)(g_fd[fi].flags & GO_NONBLOCK), q->maxmsg, q->msgsize, q->count };
        if (a1) { uint32_t nw[4] = { 0 }; uc_mem_read(g_uc, a1, nw, 16);
                  g_fd[fi].flags = (g_fd[fi].flags & ~GO_NONBLOCK) | (int)(nw[0] & GO_NONBLOCK); }
        pthread_mutex_unlock(&g_mq_lock);
        if (a2) uc_mem_write(g_uc, a2, at, 16);
        return 0;
    }
    }
    return MQ_ERR(ENOSYS);
}

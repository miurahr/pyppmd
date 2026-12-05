//
// Created by miurahr on 2021/08/07.
//

#include "ThreadDecoder.h"
#include "Buffer.h"
#include <time.h>
#ifdef __APPLE__
#include <mach/clock.h>
#include <mach/mach.h>
#endif

#ifndef _MSC_VER
int ppmd_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, unsigned long nsec) {
    //https://gist.github.com/jbenet/1087739
    struct timespec abstime;
#ifdef __APPLE__ // OS X does not have clock_gettime, use clock_get_time
    clock_serv_t cclock;
    mach_timespec_t mts;
    host_get_clock_service(mach_host_self(), CALENDAR_CLOCK, &cclock);
    clock_get_time(cclock, &mts);
    mach_port_deallocate(mach_task_self(), cclock);
    abstime.tv_sec = mts.tv_sec;
    abstime.tv_nsec = mts.tv_nsec;
#else
    clock_gettime(CLOCK_REALTIME, &abstime);
#endif
    abstime.tv_nsec += nsec;
    if (abstime.tv_nsec >= 1000000000) {
        abstime.tv_nsec = abstime.tv_nsec - 1000000000;
        abstime.tv_sec = abstime.tv_sec + 1;
    }
    return pthread_cond_timedwait(cond, mutex, &abstime);
}
#else

static DWORD nsec_to_ms(unsigned long nsec) {
    DWORD t;

    if (nsec == 0) {
        return INFINITE;
    }
    t = nsec / 1000000;
    if (t < 0) {
        t = 1;
    }
    return t;
}

int ppmd_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, unsigned long nsec) {
	pthread_testcancel();
    if (cond == NULL || mutex == NULL ) {
        return 1;
    }
	if (!SleepConditionVariableCS(cond, mutex, nsec_to_ms(nsec))) return ETIMEDOUT;
	return 0;
}
#endif

/*
 * Reader called by the range decoder on the worker thread.
 *
 * When the input buffer is exhausted, park the worker until the controller
 * supplies more input or requests termination. The condition is re-checked
 * on every wake-up, so the worker never reads past the end of the input
 * buffer. When termination is requested, return a dummy byte without touching
 * the input buffer; the worker discards the decoded symbol and exits.
 */
Byte Ppmd_thread_Reader(const void *p) {
    BufferReader *bufferReader = (BufferReader *)p;
    ppmd_info *threadInfo = bufferReader->t;
    ppmd_thread_control_t *tc = (ppmd_thread_control_t *)threadInfo->t;
    InBuffer *inBuffer = threadInfo->in;
    if (inBuffer->pos >= inBuffer->size) {
        Bool aborted;
        pthread_mutex_lock(&tc->mutex);
        while (inBuffer->pos >= inBuffer->size && !tc->abort) {
            tc->empty = True;
            pthread_cond_broadcast(&tc->inEmpty);
            do {
                pthread_cond_wait(&tc->notEmpty, &tc->mutex);
            } while (tc->empty && !tc->abort);
        }
        aborted = tc->abort;
        pthread_mutex_unlock(&tc->mutex);
        if (aborted) {
            return 0;
        }
    }
    return *((const Byte *)inBuffer->src + inBuffer->pos++);
}

Bool Ppmd_thread_decode_init(ppmd_info *threadInfo, IAllocPtr allocator) {
    threadInfo->t = IAlloc_Alloc(allocator, sizeof(ppmd_thread_control_t));
    if (threadInfo->t != NULL) {
        ppmd_thread_control_t *threadControl = (ppmd_thread_control_t *)threadInfo->t;
        pthread_mutex_init(&threadControl->mutex, NULL);
        pthread_cond_init(&threadControl->inEmpty, NULL);
        pthread_cond_init(&threadControl->notEmpty, NULL);
        threadControl->empty = False;
        threadControl->finished = True;
        threadControl->abort = False;
        threadControl->generation = 0;
        return True;
    }
    return False;
}

/*
 * Store a decoded symbol into the output buffer.
 *
 * The worker may have been parked in the Reader across decode() calls.
 * In that case the controller has installed a fresh output buffer and a new
 * length budget (and bumped the generation), so the produced-bytes counter
 * restarts for the current call.
 * Return 1 when stored, 0 when the worker must stop without writing.
 */
static int
Ppmd_thread_put(ppmd_info *threadInfo, ppmd_thread_control_t *tc, int c,
                unsigned long *generation, int *max_length, int *i) {
    int stored = 0;
    pthread_mutex_lock(&tc->mutex);
    if (!tc->abort) {
        if (tc->generation != *generation) {
            *generation = tc->generation;
            *max_length = threadInfo->max_length;
            *i = 0;
        }
        if (threadInfo->out->pos < threadInfo->out->size) {
            *((Byte *)threadInfo->out->dst + threadInfo->out->pos++) = (Byte) c;
            (*i)++;
            stored = 1;
        }
    }
    pthread_mutex_unlock(&tc->mutex);
    return stored;
}

static void
Ppmd_thread_exit(ppmd_info *threadInfo, ppmd_thread_control_t *tc, int result) {
    pthread_mutex_lock(&tc->mutex);
    threadInfo->result = result;
    tc->finished = True;
    /* Wake controller that might be waiting on input-empty condition */
    pthread_cond_broadcast(&tc->inEmpty);
    pthread_mutex_unlock(&tc->mutex);
}

static void *
Ppmd7T_decode_run(void *p) {
    ppmd_info *threadInfo = (ppmd_info *)p;
    ppmd_thread_control_t *tc = (ppmd_thread_control_t *)threadInfo->t;
    pthread_mutex_lock(&tc->mutex);
    tc->finished = False;
    CPpmd7 * cPpmd7 = (CPpmd7 *)(threadInfo->cPpmd);
    CPpmd7z_RangeDec * rc = (CPpmd7z_RangeDec *)(threadInfo->rc);
    int max_length = threadInfo->max_length;
    unsigned long generation = tc->generation;
    pthread_mutex_unlock(&tc->mutex);

    int i = 0;
    int result;
    while (i < max_length) {
        Bool outbuf_full;
        pthread_mutex_lock(&tc->mutex);
        outbuf_full = threadInfo->out->pos >= threadInfo->out->size;
        pthread_mutex_unlock(&tc->mutex);
        /*
         * Only stop when output buffer is full. Do NOT stop just because
         * input buffer appears empty, since decoder may still be able to
         * produce symbols without consuming new input bytes. If more input
         * is actually required, Reader() will park the worker and signal
         * the controller via inEmpty condition.
         */
        if (outbuf_full) {
            break;
        }
        int c = Ppmd7_DecodeSymbol(cPpmd7, rc);
        if (c == PPMD_RESULT_EOF) {
            result = PPMD_RESULT_EOF;
            goto exit;
        }
        if (c == PPMD_RESULT_ERROR) {
            result = PPMD_RESULT_ERROR;
            goto exit;
        }
        if (!Ppmd_thread_put(threadInfo, tc, c, &generation, &max_length, &i)) {
            /* Terminated, or no room left for the symbol. */
            result = PPMD_RESULT_ERROR;
            goto exit;
        }
    }
    // when success return produced size
    result = i;

    exit:
    Ppmd_thread_exit(threadInfo, tc, result);
    return NULL;
}

static int
Ppmd_thread_decode(ppmd_info *threadInfo, int max_length, void *(*run)(void *)) {
    ppmd_thread_control_t *tc = (ppmd_thread_control_t *)threadInfo->t;
    unsigned long wait = 50000;

    if (max_length <= 0) {
        /* Nothing requested; do not wake a parked worker without room
           for the symbol it is decoding. */
        return 0;
    }

    pthread_mutex_lock(&tc->mutex);
    threadInfo->max_length = max_length;
    threadInfo->result = 0;
    tc->empty = False;
    if (tc->finished) {
        tc->finished = False;
        pthread_create(&(tc->handle), NULL, run, threadInfo);
    } else {
        /* Resume the worker parked in Reader() with new input/output. */
        tc->generation++;
        pthread_cond_broadcast(&tc->notEmpty);
    }
    while (True) {
        ppmd_timedwait(&tc->inEmpty, &tc->mutex, wait);
        if (tc->empty) {
            /* Worker is parked in Reader(); it does not touch the input or
               output buffers until resumed or terminated. */
            pthread_mutex_unlock(&tc->mutex);
            return 0;
        }
        if (tc->finished) {
            pthread_mutex_unlock(&tc->mutex);
            break;
        }
    }
    pthread_join(tc->handle, NULL);
    return threadInfo->result;
}

static void
Ppmd_thread_free(ppmd_info *threadInfo, IAllocPtr allocator) {
    ppmd_thread_control_t *tc = (ppmd_thread_control_t *)threadInfo->t;
    if (tc == NULL) {
        return;
    }
    if (!(tc->finished)) {
        /* Ask the parked worker to terminate without touching buffers. */
        pthread_mutex_lock(&tc->mutex);
        tc->abort = True;
        pthread_cond_broadcast(&tc->notEmpty);
        pthread_mutex_unlock(&tc->mutex);
        pthread_join(tc->handle, NULL);
        tc->finished = True;
    }
    pthread_mutex_destroy(&tc->mutex);
    pthread_cond_destroy(&tc->inEmpty);
    pthread_cond_destroy(&tc->notEmpty);
    IAlloc_Free(allocator, tc);
    threadInfo->t = NULL;
}

int Ppmd7T_decode(CPpmd7 *cPpmd7, CPpmd7z_RangeDec *rc, OutBuffer *out, int max_length, ppmd_info *threadInfo) {
    threadInfo->cPpmd = (void *) cPpmd7;
    threadInfo->rc = (void *) rc;
    return Ppmd_thread_decode(threadInfo, max_length, Ppmd7T_decode_run);
}

void Ppmd7T_Free(CPpmd7 *cPpmd7, ppmd_info *threadInfo, IAllocPtr allocator) {
    Ppmd_thread_free(threadInfo, allocator);
}

static void *
Ppmd8T_decode_run(void *p) {
    ppmd_info *threadInfo = (ppmd_info *)p;
    ppmd_thread_control_t *tc = (ppmd_thread_control_t *)threadInfo->t;
    pthread_mutex_lock(&tc->mutex);
    tc->finished = False;
    CPpmd8 * cPpmd8 = (CPpmd8 *)(threadInfo->cPpmd);
    int max_length = threadInfo->max_length;
    unsigned long generation = tc->generation;
    pthread_mutex_unlock(&tc->mutex);

    int i = 0;
    int result;
    while (i < max_length) {
        Bool outbuf_full;
        pthread_mutex_lock(&tc->mutex);
        outbuf_full = threadInfo->out->pos >= threadInfo->out->size;
        pthread_mutex_unlock(&tc->mutex);
        /* Only stop when output buffer is full; let Reader() handle
         * input starvation by signaling controller. */
        if (outbuf_full) {
            break;
        }
        int c = Ppmd8_DecodeSymbol(cPpmd8);
        if (c == PPMD_RESULT_EOF) {
            result = PPMD_RESULT_EOF;
            goto exit;
        } else if (c == PPMD_RESULT_ERROR) {
            result = PPMD_RESULT_ERROR;
            goto exit;
        }
        if (!Ppmd_thread_put(threadInfo, tc, c, &generation, &max_length, &i)) {
            /* Terminated, or no room left for the symbol. */
            result = PPMD_RESULT_ERROR;
            goto exit;
        }
    }
    // when success return produced size
    result = i;

    exit:
    Ppmd_thread_exit(threadInfo, tc, result);
    return NULL;
}

int Ppmd8T_decode(CPpmd8 *cPpmd8, OutBuffer *out, int max_length, ppmd_info *threadInfo) {
    threadInfo->cPpmd = (void *) cPpmd8;
    threadInfo->rc = NULL;  // unused
    return Ppmd_thread_decode(threadInfo, max_length, Ppmd8T_decode_run);
}

void Ppmd8T_Free(CPpmd8 *cPpmd8, ppmd_info *threadInfo, IAllocPtr allocator) {
    Ppmd_thread_free(threadInfo, allocator);
}

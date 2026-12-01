// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file process_scanner.c
 * @brief Coalescing background process-snapshot worker.
 *
 * The worker is deliberately self-owned after start. Shutdown sets a stop flag
 * and releases the application reference without joining. If procfs or NSS is
 * pathological, the operating system can still terminate the process cleanly
 * while the detached worker retains all state it may still touch. Completion
 * callbacks are queued as idle work so presentation code always executes from
 * the GLib main loop rather than inline on the scanner thread.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "process_scanner.h"

#include "process_backend.h"

#include <glib.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

struct LsmProcessScanner {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    LsmProcessBackend *backend;
    LsmProcessScannerProvider provider;
    void *provider_context;
    LsmProcessScannerContextDestroy provider_destroy;
    LsmProcessInfo *completed;
    size_t completed_count;
    unsigned requested_flags;
    unsigned active_flags;
    atomic_uint references;
    LsmProcessScannerReadyCallback ready_callback;
    void *ready_callback_data;
    bool request_pending;
    bool scan_in_progress;
    bool result_ready;
    bool ready_dispatch_pending;
    bool stop_requested;
};

static void scanner_release(LsmProcessScanner *scanner)
{
    if (!scanner ||
        atomic_fetch_sub_explicit(&scanner->references, 1U,
                                  memory_order_acq_rel) != 1U)
        return;
    lsm_process_list_free(scanner->completed);
    lsm_process_backend_destroy(scanner->backend);
    if (scanner->provider_destroy) scanner->provider_destroy(scanner->provider_context);
    (void)pthread_cond_destroy(&scanner->condition);
    (void)pthread_mutex_destroy(&scanner->mutex);
    free(scanner);
}

static void scanner_retain(LsmProcessScanner *scanner)
{
    if (!scanner) return;
    (void)atomic_fetch_add_explicit(
        &scanner->references, 1U, memory_order_relaxed);
}

static gboolean scanner_ready_dispatch(gpointer user_data)
{
    LsmProcessScanner *scanner = user_data;
    if (!scanner) return G_SOURCE_REMOVE;

    LsmProcessScannerReadyCallback callback = NULL;
    void *callback_data = NULL;
    (void)pthread_mutex_lock(&scanner->mutex);
    scanner->ready_dispatch_pending = false;
    if (!scanner->stop_requested) {
        callback = scanner->ready_callback;
        callback_data = scanner->ready_callback_data;
    }
    (void)pthread_mutex_unlock(&scanner->mutex);

    if (callback) callback(callback_data);
    return G_SOURCE_REMOVE;
}

static void scanner_ready_dispatch_destroy(gpointer user_data)
{
    scanner_release(user_data);
}

static void scanner_queue_ready_dispatch(LsmProcessScanner *scanner)
{
    /* g_main_context_invoke_full() may execute immediately in the calling
     * thread when it can acquire the context. A process-ready callback can
     * enter GTK presentation code, so force a real main-loop turn instead. */
    (void)g_idle_add_full(
        G_PRIORITY_DEFAULT, scanner_ready_dispatch, scanner,
        scanner_ready_dispatch_destroy);
}

static void *scanner_thread_main(void *user_data)
{
    LsmProcessScanner *scanner = user_data;
    if (!scanner) return NULL;

    for (;;) {
        unsigned flags = LSM_PROCESS_SCAN_NONE;
        (void)pthread_mutex_lock(&scanner->mutex);
        while (!scanner->request_pending && !scanner->stop_requested)
            (void)pthread_cond_wait(&scanner->condition, &scanner->mutex);
        if (scanner->stop_requested) {
            (void)pthread_mutex_unlock(&scanner->mutex);
            break;
        }
        flags = scanner->requested_flags;
        scanner->active_flags = flags;
        scanner->request_pending = false;
        scanner->scan_in_progress = true;
        (void)pthread_mutex_unlock(&scanner->mutex);

        LsmProcessInfo *processes = NULL;
        const size_t count = scanner->provider
            ? scanner->provider(scanner->backend, &processes, flags, scanner->provider_context)
            : lsm_process_scan(scanner->backend, &processes, flags);
        const bool scan_succeeded = processes != NULL;

        bool dispatch_ready = false;
        (void)pthread_mutex_lock(&scanner->mutex);
        scanner->scan_in_progress = false;
        if (scanner->stop_requested) {
            (void)pthread_mutex_unlock(&scanner->mutex);
            lsm_process_list_free(processes);
            break;
        }
        if (scan_succeeded) {
            lsm_process_list_free(scanner->completed);
            scanner->completed = processes;
            scanner->completed_count = count;
            scanner->result_ready = true;
            if (scanner->ready_callback &&
                !scanner->ready_dispatch_pending) {
                scanner->ready_dispatch_pending = true;
                scanner_retain(scanner);
                dispatch_ready = true;
            }
        } else {
            /* Keep the last completed snapshot authoritative. A backend failure
             * is not the same thing as a valid machine with zero processes. */
            lsm_process_list_free(processes);
        }
        (void)pthread_mutex_unlock(&scanner->mutex);
        if (dispatch_ready)
            scanner_queue_ready_dispatch(scanner);
    }

    scanner_release(scanner);
    return NULL;
}

LsmProcessScanner *lsm_process_scanner_create(void)
{
    return lsm_process_scanner_create_with_provider(NULL, NULL, NULL);
}

LsmProcessScanner *lsm_process_scanner_create_with_provider(
    LsmProcessScannerProvider provider, void *context,
    LsmProcessScannerContextDestroy destroy)
{
    LsmProcessScanner *scanner = calloc(1U, sizeof(*scanner));
    if (!scanner) return NULL;
    if (pthread_mutex_init(&scanner->mutex, NULL) != 0) {
        free(scanner);
        return NULL;
    }
    if (pthread_cond_init(&scanner->condition, NULL) != 0) {
        (void)pthread_mutex_destroy(&scanner->mutex);
        free(scanner);
        return NULL;
    }
    scanner->backend = lsm_process_backend_create();
    if (!scanner->backend) {
        (void)pthread_cond_destroy(&scanner->condition);
        (void)pthread_mutex_destroy(&scanner->mutex);
        free(scanner);
        return NULL;
    }

    scanner->provider = provider;
    scanner->provider_context = context;
    scanner->request_pending = true;
    scanner->requested_flags = LSM_PROCESS_SCAN_EXECUTABLE;
    atomic_init(&scanner->references, 2U);
    const int thread_error = pthread_create(
        &scanner->thread, NULL, scanner_thread_main, scanner);
    if (thread_error != 0) {
        atomic_store_explicit(&scanner->references, 1U, memory_order_release);
        scanner_release(scanner);
        return NULL;
    }
    if (pthread_detach(scanner->thread) != 0) {
        (void)pthread_mutex_lock(&scanner->mutex);
        scanner->stop_requested = true;
        (void)pthread_cond_signal(&scanner->condition);
        (void)pthread_mutex_unlock(&scanner->mutex);
        (void)pthread_join(scanner->thread, NULL);
        atomic_store_explicit(&scanner->references, 1U, memory_order_release);
        scanner_release(scanner);
        return NULL;
    }
    /* The caller reference prevents final release until this function returns. */
    scanner->provider_destroy = destroy;
    return scanner;
}

void lsm_process_scanner_set_ready_callback(
    LsmProcessScanner *scanner,
    LsmProcessScannerReadyCallback callback,
    void *user_data)
{
    if (!scanner) return;

    bool dispatch_ready = false;
    (void)pthread_mutex_lock(&scanner->mutex);
    if (!scanner->stop_requested) {
        scanner->ready_callback = callback;
        scanner->ready_callback_data = callback ? user_data : NULL;
        if (callback && scanner->result_ready &&
            !scanner->ready_dispatch_pending) {
            scanner->ready_dispatch_pending = true;
            scanner_retain(scanner);
            dispatch_ready = true;
        }
    }
    (void)pthread_mutex_unlock(&scanner->mutex);

    if (dispatch_ready)
        scanner_queue_ready_dispatch(scanner);
}

bool lsm_process_scanner_request(LsmProcessScanner *scanner,
                                 unsigned scan_flags)
{
    if (!scanner) return false;
    (void)pthread_mutex_lock(&scanner->mutex);
    if (scanner->stop_requested) {
        (void)pthread_mutex_unlock(&scanner->mutex);
        return false;
    }
    if (scanner->scan_in_progress) {
        /* Timer requests matching the work already in flight are redundant.
         * A changed enrichment request (for example opening Details) is kept as
         * one follow-up scan so newly visible fields do not wait indefinitely. */
        if (scan_flags == scanner->active_flags) {
            /*
             * The active scan already satisfies the newest request. Cancel
             * older queued enrichment from a view that is no longer selected,
             * rather than performing obsolete work after this scan completes.
             */
            scanner->request_pending = false;
        } else {
            scanner->requested_flags = scan_flags;
            scanner->request_pending = true;
        }
        (void)pthread_mutex_unlock(&scanner->mutex);
        return true;
    }
    scanner->requested_flags = scan_flags;
    if (!scanner->request_pending) {
        scanner->request_pending = true;
        (void)pthread_cond_signal(&scanner->condition);
    }
    (void)pthread_mutex_unlock(&scanner->mutex);
    return true;
}

bool lsm_process_scanner_take(LsmProcessScanner *scanner,
                              LsmProcessInfo **processes,
                              size_t *count)
{
    if (!scanner || !processes || !count) return false;
    *processes = NULL;
    *count = 0U;
    (void)pthread_mutex_lock(&scanner->mutex);
    if (!scanner->result_ready) {
        (void)pthread_mutex_unlock(&scanner->mutex);
        return false;
    }
    *processes = scanner->completed;
    *count = scanner->completed_count;
    scanner->completed = NULL;
    scanner->completed_count = 0U;
    scanner->result_ready = false;
    (void)pthread_mutex_unlock(&scanner->mutex);
    return true;
}

void lsm_process_scanner_destroy(LsmProcessScanner *scanner)
{
    if (!scanner) return;
    (void)pthread_mutex_lock(&scanner->mutex);
    scanner->stop_requested = true;
    scanner->ready_callback = NULL;
    scanner->ready_callback_data = NULL;
    scanner->request_pending = false;
    (void)pthread_cond_signal(&scanner->condition);
    (void)pthread_mutex_unlock(&scanner->mutex);
    scanner_release(scanner);
}

/*
 * PitchLab - RT-Alloc-/Lock-Trap fuer Tests (WP-02) - Implementierung
 *
 * Siehe pl_rt_guard.h fuer Mechanismus, Plattform-Annahme und Grenzen.
 *
 * Kurzfassung des Mechanismus auf dieser Plattform (Linux/ELF, GNU ld):
 *   PL_RT_GUARD_USE_WRAP=1 -> CMake setzt
 *     -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
 *     -Wl,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=memalign,--wrap=valloc
 *   und dieses Modul stellt die gleichnamigen __wrap_*-Funktionen bereit.
 *   Alle Referenzen aus den gelinkten Objekten werden darauf umgebogen;
 *   ausserhalb einer Region wird an __real_* delegiert.
 *
 * Die Erfassung ist selbst allokationsfrei (feste Tabellen) und ohne Lock
 * (atomarer int-Zaehler, in der Praxis lock-free). Die aktive Phase/Tiefe ist
 * pro Thread (_Thread_local), sodass nur der Audio-Thread geprueft wird.
 */

#if !defined(_GNU_SOURCE)
#  define _GNU_SOURCE 1
#endif

#include "pl_rt_guard.h"

#include <stddef.h>
#include <stdlib.h>
#include <stdatomic.h>

#if defined(PL_RT_GUARD_USE_WRAP)
#  define PL_RT_GUARD_WRAP_ACTIVE 1
extern void* __real_malloc(size_t size);
extern void* __real_calloc(size_t nmemb, size_t size);
extern void* __real_realloc(void* ptr, size_t size);
extern void  __real_free(void* ptr);
extern void* __real_aligned_alloc(size_t alignment, size_t size);
extern int   __real_posix_memalign(void** memptr, size_t alignment, size_t size);
extern void* __real_memalign(size_t alignment, size_t size);
extern void* __real_valloc(size_t size);
#else
#  define PL_RT_GUARD_WRAP_ACTIVE 0
#endif

typedef struct {
    const char* phase;
    const char* kind;
} PL_RtViolation;

static PL_RtViolation     g_viol[PL_RT_GUARD_MAX_VIOLATIONS];
static atomic_int         g_violCount = 0;
static atomic_int         g_lockCount = 0;
static const char*        g_lockLog[PL_RT_GUARD_MAX_LOCKS];

/* Pro Thread: Verschachtelungstiefe und aktuelle Phase. */
static _Thread_local int         t_depth = 0;
static _Thread_local const char* t_phase = NULL;

/* ------------------------------------------------------------------ */
/*                          Erfassung (intern)                        */
/* ------------------------------------------------------------------ */

static void pl_rt_guard_record(const char* kind)
{
    int idx;

    if (t_depth <= 0)
        return;

    idx = atomic_fetch_add(&g_violCount, 1);
    if (idx >= 0 && idx < PL_RT_GUARD_MAX_VIOLATIONS) {
        g_viol[idx].phase = (t_phase != NULL) ? t_phase : "(unbekannt)";
        g_viol[idx].kind  = kind;
    }
}

/* ------------------------------------------------------------------ */
/*                     Oeffentliche Guard-API                         */
/* ------------------------------------------------------------------ */

void pl_rt_guard_enter(const char* phase)
{
    t_phase = phase;
    t_depth++;
}

void pl_rt_guard_exit(void)
{
    if (t_depth > 0) {
        t_depth--;
        if (t_depth == 0)
            t_phase = NULL;
    }
}

void pl_rt_guard_reset(void)
{
    int i;

    atomic_store(&g_violCount, 0);
    atomic_store(&g_lockCount, 0);
    for (i = 0; i < PL_RT_GUARD_MAX_VIOLATIONS; i++) {
        g_viol[i].phase = NULL;
        g_viol[i].kind  = NULL;
    }
    for (i = 0; i < PL_RT_GUARD_MAX_LOCKS; i++)
        g_lockLog[i] = NULL;
}

int pl_rt_guard_violation_count(void)
{
    return (int)atomic_load(&g_violCount);
}

int pl_rt_guard_violation_at(int i, const char** phase, const char** kind)
{
    int count = (int)atomic_load(&g_violCount);

    if (i < 0 || i >= count || i >= PL_RT_GUARD_MAX_VIOLATIONS)
        return 0;

    if (phase != NULL)
        *phase = g_viol[i].phase;
    if (kind != NULL)
        *kind = g_viol[i].kind;
    return 1;
}

void pl_rt_guard_note_lock(const char* what)
{
    int idx;

    if (t_depth <= 0)
        return;

    idx = atomic_fetch_add(&g_lockCount, 1);
    if (idx >= 0 && idx < PL_RT_GUARD_MAX_LOCKS)
        g_lockLog[idx] = (what != NULL) ? what : "(unbekannt)";

    pl_rt_guard_record("lock");
}

int pl_rt_guard_lock_count(void)
{
    return (int)atomic_load(&g_lockCount);
}

int pl_rt_guard_lock_at(int i, const char** what)
{
    int count = (int)atomic_load(&g_lockCount);

    if (i < 0 || i >= count || i >= PL_RT_GUARD_MAX_LOCKS)
        return 0;
    if (what != NULL)
        *what = g_lockLog[i];
    return 1;
}

int pl_rt_guard_mechanism_available(void)
{
    return PL_RT_GUARD_WRAP_ACTIVE;
}

const char* pl_rt_guard_mechanism_name(void)
{
#if PL_RT_GUARD_WRAP_ACTIVE
    return "GNU ld --wrap=malloc,calloc,realloc,free,"
           "aligned_alloc,posix_memalign,memalign,valloc (Linux/ELF)";
#else
    return "inaktiv: PL_RT_GUARD_USE_WRAP nicht gesetzt "
           "(PL_RT_CHECK=OFF oder kein --wrap-Linker)";
#endif
}

int pl_rt_guard_depth(void)
{
    return t_depth;
}

/* ------------------------------------------------------------------ */
/*                 Linkzeit-Wrapper (nur bei PL_RT_CHECK)             */
/* ------------------------------------------------------------------ */

#if PL_RT_GUARD_WRAP_ACTIVE

void* __wrap_malloc(size_t size)
{
    pl_rt_guard_record("malloc");
    return __real_malloc(size);
}

void* __wrap_calloc(size_t nmemb, size_t size)
{
    pl_rt_guard_record("calloc");
    return __real_calloc(nmemb, size);
}

void* __wrap_realloc(void* ptr, size_t size)
{
    pl_rt_guard_record("realloc");
    return __real_realloc(ptr, size);
}

void __wrap_free(void* ptr)
{
    pl_rt_guard_record("free");
    __real_free(ptr);
}

void* __wrap_aligned_alloc(size_t alignment, size_t size)
{
    pl_rt_guard_record("aligned_alloc");
    return __real_aligned_alloc(alignment, size);
}

int __wrap_posix_memalign(void** memptr, size_t alignment, size_t size)
{
    pl_rt_guard_record("posix_memalign");
    return __real_posix_memalign(memptr, alignment, size);
}

void* __wrap_memalign(size_t alignment, size_t size)
{
    pl_rt_guard_record("memalign");
    return __real_memalign(alignment, size);
}

void* __wrap_valloc(size_t size)
{
    pl_rt_guard_record("valloc");
    return __real_valloc(size);
}

#endif /* PL_RT_GUARD_WRAP_ACTIVE */

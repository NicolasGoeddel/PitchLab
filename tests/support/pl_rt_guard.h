/*
 * PitchLab - RT-Alloc-/Lock-Trap fuer Tests (WP-02)
 *
 * ZWECK
 *   Erkennt Allokationen/Freigaben, die waehrend einer geschuetzten Region
 *   (typisch: ein Block im simulierten Audio-Thread) auftreten, und erlaubt
 *   das explizite Melden von Lock-Verdacht. Reines C11, keine C++-Features,
 *   keine Host-(JUCE/DPF-)Abhaengigkeit.
 *
 * MECHANISMUS (welcher greift)
 *   Der Test-Link bekommt von CMake (PL_RT_CHECK=ON) die GNU-ld-Optionen
 *       -Wl,--wrap=malloc -Wl,--wrap=calloc
 *       -Wl,--wrap=realloc -Wl,--wrap=free
 *       -Wl,--wrap=aligned_alloc -Wl,--wrap=posix_memalign
 *       -Wl,--wrap=memalign -Wl,--wrap=valloc
 *   Damit biegt der Linker ALLE noch unaufgeloesten Referenzen auf diese
 *   Symbole aus den beteiligten Objektdateien (u. a. third_party/md_malloc/
 *   md_malloc.c, src/dsp/pl_fft.c, third_party/kissfft) auf die hier
 *   definierten __wrap_*-Funktionen um. Ausserhalb einer geschuetzten Region
 *   delegieren diese unveraendert an __real_*.
 *
 * PLATTFORM-ANNAHME
 *   - ELF/Linux mit einem Linker, der --wrap unterstuetzt (GNU ld, gold, lld).
 *   - PL_RT_GUARD_USE_WRAP wird ausschliesslich dann gesetzt, wenn CMake die
 *     Wrap-Flags aktiviert hat (PL_RT_CHECK=ON). Ist das Makro NICHT gesetzt,
 *     ist der Guard bewusst inaktiv und meldet das ueber
 *     pl_rt_guard_mechanism_available() == 0. Es wird also NICHT stillschweigend
 *     "nichts geprueft", sondern die Nicht-Verfuegbarkeit ist abfragbar.
 *
 * GRENZEN (bewusst dokumentiert)
 *   - --wrap erfasst nur Referenzen aus den gelinkten Objektdateien, nicht die
 *     internen Allokationen der C-Bibliothek (z. B. in printf/strdup/opendir).
 *     Der zu pruefende Audio-Pfad (src/dsp, src/midi) allokiert ausschliesslich
 *     ueber md_malloc/pl_fft -> diese Referenzen werden erfasst.
 *   - Geprueft wird genau der Thread, der pl_rt_guard_enter() aufgerufen hat
 *     (Tiefe/Phase sind _Thread_local). Damit ist ein einzelner Audio-Thread
 *     korrekt abgedeckt; Allokationen anderer Threads erzeugen keine
 *     Fehlalarme.
 *   - Kein globales pthread_mutex-Wrapping: Der vorhandene Kern (src/dsp,
 *     src/midi) verwendet im Audio-Pfad keine pthread-Mutexe; ein Linkzeit-
 *     Wrapping von pthread_mutex_lock wuerde auch libc-/Host-interne Sperren
 *     erfassen und unverhaeltnismaessig viele Fehlalarme erzeugen. Stattdessen
 *     gibt es den gezielten Hook pl_rt_guard_note_lock() fuer kuenftige
 *     Wrap-Punkte.
 *   - Die Erfassung selbst ist allokationsfrei und ohne Lock: fester
 *     Ring-/Tabelle-Speicher plus atomarer Zaehler (lock-free int). Damit ist
 *     sie fuer den Audio-Thread geeignet und erzeugt keine Selbstverstoesse.
 */

#ifndef PL_RT_GUARD_H_INCLUDED
#define PL_RT_GUARD_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Maximale Anzahl gespeicherter Einzelverstoesse (Zaehler kann weiterlaufen). */
#define PL_RT_GUARD_MAX_VIOLATIONS ( 64 )

/* Maximale Anzahl gespeicherter Lock-Meldungen. */
#define PL_RT_GUARD_MAX_LOCKS      ( 32 )

/* Betritt eine geschuetzte Region. `phase` ist ein statischer String, der bei
 * einem Verstoss mitgespeichert wird (z. B. "mono block=64"). Verschachtelung
 * ist erlaubt; die zuletzt gesetzte Phase gilt fuer die inneren Aufrufe. */
void pl_rt_guard_enter(const char* phase);

/* Verlaesst die geschuetzte Region. */
void pl_rt_guard_exit(void);

/* Loescht Zaehler und gespeicherte Eintraege. Aendert die aktuelle Tiefe
 * NICHT (kann also auch innerhalb einer Region aufgerufen werden). */
void pl_rt_guard_reset(void);

/* Anzahl der Allokations-/Freigabe-/Lock-Verstoesse seit dem letzten Reset. */
int pl_rt_guard_violation_count(void);

/* Liest Verstoss i (0-basiert) aus. Rueckgabe 1 = gueltig, 0 = ungueltig.
 * `phase`/`kind` duerfen NULL sein. `kind` ist "malloc"/"calloc"/"realloc"/
 * "free"/"aligned_alloc"/"posix_memalign"/"memalign"/"valloc"/"lock".
 * Die zurueckgegebenen Zeiger sind statische Literale bzw. die beim enter()
 * uebergebene Phase. */
int pl_rt_guard_violation_at(int i, const char** phase, const char** kind);

/* Meldet einen Lock-Verdacht. Wirkt nur innerhalb einer geschuetzten Region
 * (ausserhalb: No-Op, damit z. B. Setup-Code nicht faelschlich als Verstoss
 * zaehlt). Wird als Verstoss mit kind == "lock" gezaehlt. */
void pl_rt_guard_note_lock(const char* what);

/* Anzahl gespeicherter Lock-Meldungen (Teilmenge von violation_count). */
int pl_rt_guard_lock_count(void);

/* Liest Lock-Meldung i aus. Rueckgabe 1 = gueltig, 0 = ungueltig. */
int pl_rt_guard_lock_at(int i, const char** what);

/* 1, wenn ein Trap-Mechanismus einkompiliert ist; 0 sonst (PL_RT_CHECK=OFF). */
int pl_rt_guard_mechanism_available(void);

/* Lesbarer Name des aktiven bzw. inaktiven Mechanismus. */
const char* pl_rt_guard_mechanism_name(void);

/* Aktuelle Verschachtelungstiefe des aufrufenden Threads (Diagnose). */
int pl_rt_guard_depth(void);

#ifdef __cplusplus
}
#endif

#endif /* PL_RT_GUARD_H_INCLUDED */

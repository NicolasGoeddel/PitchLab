/*
 * PitchLab - WP-61: LPC-Zerlegung in Anregung und Klangkörper (Zeitbereich)
 *
 * Reines C11, keine Host-Abhaengigkeit. Alle Puffer werden in create()/
 * prepare() angelegt; im Audio-Pfad wird nur gerechnet (keine Allokation,
 * keine Sperre, kein Log, kein String-Lookup).
 *
 * ---------------------------------------------------------------------------
 * ZWECK
 * ---------------------------------------------------------------------------
 * PSOLA kann Tonhoehe und Formanten im Zeitbereich nicht unabhaengig
 * einstellen: Setzt man Koerner unveraendert in neuen Abstaenden, loeschen sich
 * benachbarte Koerner aus (Phasenkollision, WP-48d nachgewiesen: Formantpegel
 * 0,0001, Pegel halbiert, Klick 0,714). Deshalb wird das Signal VOR der
 * Tonhoehenbearbeitung in seine beiden Anteile zerlegt:
 *
 *   1. LPC-Analyse je Block: Vorhersagekoeffizienten A(z) beschreiben die
 *      Spektralhuellkurve, also die Formanten (Ordnung 32 bei 48 kHz).
 *   2. Residuum (inverse Filterung, FIR): e[n] = x[n] - sum(a[k]*x[n-k]).
 *      Das Ergebnis ist flach - es enthaelt nur die Grundton-Anregung, keine
 *      Formanten. Darauf arbeitet PSOLA ohne Resonanzkollisionen.
 *   3. Forward-Filter (IIR): y[n] = e'[n] + sum(a[k]*y[n-k]). Damit bekommt
 *      das verschobene Signal seinen urspruenglichen Klangkoerper zurueck -
 *      die Formanten stehen wieder an ihrer alten Frequenz.
 *
 * WP-63: Zwei Korrekturen fuer starkes Up-Pitching.
 *   - ADAPTIVE BANDWIDTH EXPANSION: Bei Faktor 2 liegen die Harmonischen rund
 *     300 Hz auseinander, die Formantgipfel sind aber nur 100-150 Hz breit -
 *     die Anregung verfehlt sie, der Pegel bricht ein. Deshalb werden die
 *     Koeffizienten des Synthesefilters mit gamma^i gedaempft
 *     (gamma = 1 - 0,02*(f-1), bei f = 2 also 0,98). Die Pole ruecken zum
 *     Ursprung, die Gipfel werden breiter. Bei f <= 1 bleibt gamma = 1.
 *     Der Gleichgewinn wird gegengerechnet, damit das Umschalten pegelneutral
 *     beginnt.
 *   - (ENTFERNT 2026-11-15) Ein fester Hochpass 75 Hz hinter der De-Emphasis
 *     sollte Anteile bei f0/2 daempfen, die beim Up-Pitch durch die
 *     Kornwiederholung entstehen. Die Messung ueber 66 Faelle hat gezeigt,
 *     dass ohne ihn keine hoerbare Subharmonische entsteht, er aber Grundwelle
 *     und Klangtreue kostet. Er ist entfernt; den Schutz unterhalb der
 *     Ausgangsgrundfrequenz uebernimmt der Tracking-Hochpass (WP-66).
 *
 * ---------------------------------------------------------------------------
 * ZEITBEZUG DER KOEFFIZIENTEN (wichtig)
 * ---------------------------------------------------------------------------
 * Die Formanten des ausgegebenen Materials stammen aus der Analysezeit
 * (Ausgabe minus PSOLA-Latenz). Wuerde man beim Forward-Filtern die
 * AKTUELLEN Koeffizienten verwenden, laege der Filter ueber den falschen
 * Vokal (bei schnellen Vokalwechseln hoerbar). Deshalb werden die
 * Koeffizientensaetze mit ihrer Analysezeit in einem kleinen Ring gehalten
 * und beim Forward-Filtern der Satz verwendet, der zur Ausgabezeit passt
 * (pl_lpc_set_delay).
 *
 * ---------------------------------------------------------------------------
 * GRENZEN
 * ---------------------------------------------------------------------------
 * - Ordnung 32 loest Formanten bis etwa 5 kHz; hoehere Zischlaute werden nur
 *   grob erfasst (fuer Sprache ausreichend, fuer Zymbeln nicht).
 * - Der Gewinn des Forward-Filters haengt von der LPC-Verstaerkung ab; bei
 *   Stille wird bewusst NICHT gefiltert (A = Identitaet), sonst rauscht es.
 * - Das Verfahren ist deterministisch: gleicher Eingang -> bit-gleiches
 *   Residuum und bit-gleiche Ausgabe.
 */

#ifndef PL_LPC_H_INCLUDED
#define PL_LPC_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Vorhersageordnung. Bei 48 kHz loest Ordnung 32 die Huelle nur bis etwa
 * 750 Hz Polabstand auf - ein sprachtypischer Formant bei 1 kHz wurde damit
 * nachweislich nicht erfasst (Messung: |1/A| hatte bei 1,1 kHz keine Spitze).
 * Ordnung 64 halbiert den Polabstand (rund 375 Hz). */
#define PL_LPC_ORDER            ( 64 )

/* C3: Formant-NN ist auf 48 kHz trainiert; oberhalb dieser Rate wird
 * automatisch auf den 96-kHz-harten Cepstrum-LPC-Pfad umgeschaltet. */
#define PL_FNN_MAX_SAFE_SR      ( 54000.0 )

/* Pre-Emphasis-Koeffizient der Analyse: x[n] = raw[n] - c*raw[n-1] vor der
 * Autokorrelation (6 dB/Oktave), De-Emphasis nach dem Forward-Filter.
 * Die Analyzer-Anzeige rechnet diese Neigung aus der Huelle heraus, damit sie
 * mit dem rohen Eingangsspektrum vergleichbar ist - deshalb ist der Wert hier
 * oeffentlich (eine Wahrheit, kein Duplikat). */
/* WP-75: Die Pre-Emphasis ist nicht mehr fest, sondern folgt aus der
 * Samplerate. Eckfrequenz 50 Hz: alpha = exp(-2*pi*fc/fs). Damit liegt die
 * Nullstelle bei jeder Rate an derselben physikalischen Frequenz; bei 48 kHz
 * ergibt das 0,9935 statt der frueheren 0,95 - unter 800 Hz bleibt dadurch
 * Analyse-Aufloesung erhalten, die der feste Wert verschenkt hat. */
#define PL_LPC_PREEMPH_FC_HZ    ( 50.0 )

/* alpha fuer eine Samplerate (Control-Thread oder Analyse-Setup). */
double pl_lpc_preemphasis_alpha(double sampleRate);

/* Analysefenster in Samples (42,7 ms bei 48 kHz): laenger als zwei Perioden
 * der tiefsten Stimme, damit die Autokorrelation den Grundton sicher sieht. */
#define PL_LPC_WIN_SAMPLES      ( 2048 )

/* Koeffizienten werden alle PL_LPC_UPDATE Samples neu geschaetzt. */
#define PL_LPC_UPDATE_SAMPLES   ( 128 )

/* Anzahl gespeicherter Koeffizientensaetze (Zeitbezug, siehe oben).
 * 256 * 128 = 32768 Samples (682 ms @ 48 kHz, 341 ms @ 96 kHz), deckt auch
 * lange Pitch-Sync-Fenster (z. B. 80-200 ms) bei 96 kHz sauber ab. */
#define PL_LPC_HISTORY          ( 256 )

/* WP-63/WP-68: Bandwidth Expansion.
 * PL_LPC_BWE_BASE ist die Daempfung, die IMMER wirkt (auch bei Faktor 1):
 * Die Analyse bildet bei Vokalen mit Atem-/Rauschanteil sehr scharfe Pole aus,
 * und die springen von Block zu Block. Ein gedämpfter Polsatz ist weniger
 * empfindlich. PL_LPC_BWE_SLOPE weitet bei Up-Pitch zusaetzlich auf
 * (bei f = 2 ist gamma dann 0,95), PL_LPC_BWE_MIN ist die Untergrenze
 * (bei f = 4 waere gamma 0,91). */
/* Messung 2026-11-13: Eine Grunddaempfung von 0,99 (Polradius 0,99 -> 0,96)
 * nimmt dem Formantberg seine Praegnanz (Band-Ratio +5,4 -> +0,4 dB). Sie ist
 * deshalb wieder auf 1,0 zurueckgenommen; die Expansion wirkt nur noch bei
 * Up-Pitch, dort aber BEIDSEITIG (Whitening und Forward gleich), was der
 * eigentliche Gewinn von WP-67 ist. */
#ifndef PL_LPC_BWE_BASE
#define PL_LPC_BWE_BASE         ( 1.00 )
#endif
#ifndef PL_LPC_BWE_SLOPE
#define PL_LPC_BWE_SLOPE        ( 0.02 )
#endif
#ifndef PL_LPC_BWE_MIN
#define PL_LPC_BWE_MIN          ( 0.95 )
#endif

/* Guete des Tracking-Hochpasses (WP-66, Butterworth-Charakter). Der frueher
 * zusaetzlich vorhandene feste 75-Hz-Hochpass ist am 2026-11-15 entfernt; er
 * hat sich als unnoetig erwiesen (siehe Dateikopf von pl_lpc.c). PL_LPC_HP_Q
 * wird nur noch vom Tracking-Hochpass benutzt. */
#define PL_LPC_HP_Q             ( 0.70710678 )

typedef struct PL_Lpc PL_Lpc;

PL_Lpc* pl_lpc_create(int channels, double sampleRate, int maxBlock);
void    pl_lpc_destroy(PL_Lpc** l);

/* Konfiguration (Control-Thread). Setzt Puffer und Filterzustaende zurueck.
 * Rueckgabe 1 = Erfolg, 0 = Allokation fehlgeschlagen. */
int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock);
void pl_lpc_reset(PL_Lpc* l);

/* Zeitversatz in Samples, um den das Forward-Filter den Koeffizientensatz
 * gegenueber der Analyse verzoegert (PSOLA-Latenz). */
void pl_lpc_set_delay(PL_Lpc* l, int delaySamples);

/*
 * WP-62-Rest: Laufzeit-Ordnung des Analyse-/Synthesefilters (4 .. PL_LPC_ORDER).
 *
 * Die Puffer sind auf die MAXIMALE Ordnung (PL_LPC_ORDER = 64) dimensioniert.
 * Eine Aenderung der wirksamen Ordnung aendert daher NUR Schleifengrenzen
 * ueber bereits vorallokierte Arrays - es wird nie neu allokiert und nie neu
 * dimensioniert. Damit ist die Aenderung im Audio-Thread unbedenklich und
 * braucht keinen Rekonfigurations-Request; der Aufruf erfolgt dennoch auf dem
 * Message-Thread (Parameter-Spiegel wie formantMix). Werte ausserhalb des
 * Bereichs werden geklemmt (4 .. PL_LPC_ORDER).
 */
void pl_lpc_set_order(PL_Lpc* l, int order);
int  pl_lpc_get_order(const PL_Lpc* l);

/* WP-63: Pitch-Faktor fuer die adaptive Bandwidth Expansion.
 * Beim Up-Pitching liegen die Harmonischen so weit auseinander, dass sie die
 * schmalen LPC-Gipfel verfehlen (Energieverlust). Deshalb werden die Pole im
 * Synthesefilter mit gamma^i gedaempft: gamma = 1 - PL_LPC_BWE_SLOPE*(f-1),
 * begrenzt auf [PL_LPC_BWE_MIN, 1]. Bei f <= 1 bleibt gamma = 1 (scharfe
 * Formanten, Down-Pitch klingt bereits gut). Audio-Thread, allokationsfrei. */
void pl_lpc_set_factor(PL_Lpc* l, double factor);

/* WP-62: Formant-Shift-Ratio 0..1.
 *
 *   1.0 = Formanten bleiben an ihrer Frequenz (bisheriges Verhalten).
 *   0.0 = Formanten wandern vollstaendig mit dem Pitch-Faktor.
 *
 * Dazwischen wird die Huellkurve mit alpha = fakt^ (1 - ratio) skaliert:
 * bei Faktor 2.0 und ratio = 0,8 liegen die Formanten 15 % hoeher, was eine
 * etwas kuerzere Vokal trakt-Laenge simuliert (weibliche Anatomie) und den
 * "Micky-Maus"-Effekt des vollstaendigen Einfrierens vermeidet.
 *
 * Umsetzung: Bei ratio != 1 wird die Impulsantwort des Formantfilters
 * erzeugt und mit Schrittweite alpha abgetastet (h'(n) = h(alpha*n)). Das
 * verschiebt alle Resonanzen um alpha und daempft sie dabei leicht (r^alpha),
 * also stabil. Bei ratio = 1 bleibt der guenstige IIR-Pfad aktiv.
 * Audio-Thread, allokationsfrei. */
void pl_lpc_set_formant_shift(PL_Lpc* l, double ratio);
double pl_lpc_get_formant_shift(const PL_Lpc* l);

/* WP-98: Direkte, pitch-unabhaengige Formant-Skalierung (1.0 = neutral,
 * bit-identisch; z. B. 0.88..1.12 fuer Formant-Humanizing). Bereich [0.5, 2.0].
 * Reine Konfiguration, allokationsfrei; wirkt nur im IIR-Pfad (formantShift
 * >= 0.999), sonst multiplikativ mit der Impulsantwort-Stauchung. */
void   pl_lpc_set_formant_scale(PL_Lpc* l, double scale);
double pl_lpc_get_formant_scale(const PL_Lpc* l);

/* WP-DPF-UI (nur Diagnose): aktueller Attack-Burst-Schutzfaktor 0.02..1.0.
 * 1.0 = kein Eingriff. Reines Lesen eines Diagnosefelds, kein Audio-Pfad-
 * Aufruf, keine Verhaltensaenderung. */
double pl_lpc_get_burst_gain(const PL_Lpc* l);

/*
 * WP-70a: Praegestaerke der Formant-Stufe, 0 .. 1.
 *
 * 1.0 = voller Formant-Erhalt (LPC-Kette wie bisher), 0.0 = neutral (kein
 * Filter, das Signal geht unveraendert durch).
 *
 * Die Wirkung wird als zusaetzliche Daempfung der Polradien gerechnet
 * (a_k * (gamma * mix)^k), NICHT als Dry/Wet-Mix im Zeitbereich. Ein Mix
 * zweier Signale mit unterschiedlicher Gruppenlaufzeit wuerde kammfiltern;
 * hier gibt es nur einen Pfad, und bei mix = 0 verschwinden die Pole ganz
 * (A(z) = 1). Latenz und Phasenlage bleiben damit ueber den ganzen
 * Regelbereich identisch.
 *
 * Der Uebergang wird mit 20 ms geglaettet. Wirksam nur im Formant-Pfad
 * (formantMode PRESERVE).
 */
void   pl_lpc_set_formant_mix(PL_Lpc* l, double mix);
double pl_lpc_get_formant_mix(const PL_Lpc* l);

/* WP-101: Hyperbolische Kennlinie fuer Formant Depth (Phase-0-kalibriert an
 * PSOLA+LPC Preserve/Flatten, MAE 3,6..4,4 %):
 *   g(t) = t / (t + alpha * (1 - t)),  alpha = 0.025.
 * Exakte Endpunkte: g(0) == 0.0 (neutral), g(1) == 1.0 (bit-identisch).
 * Gemeinsam genutzt von pl_lpc.c (Audio-Pfad) und DpfVizStage.cpp (Analyzer). */
#define PL_LPC_MIX_CURVE_ALPHA ( 0.025 )

double pl_lpc_mix_curve(double mix);

/*
 * WP-75: neuronales Formant-Mapping zu-/abschalten (Choice "bewahren (NN)").
 *
 * 0 (Default): klassischer Pfad, die LPC-Kette nutzt die geglaetteten k
 *              unveraendert -> bit-identisch zum Bestand.
 * 1         : die ersten 12 k werden vor dem Filteraufbau durch die
 *              Netzvorhersage ersetzt (nur bei PL_ENABLE_FORMANT_NN wirksam).
 *
 * Reine Konfiguration (Control-Thread), kein Audio-Thread-Aufruf.
 */
void pl_lpc_set_nn_enabled(PL_Lpc* l, int enabled);
int  pl_lpc_get_nn_enabled(const PL_Lpc* l);

/* Paket H: Modellwahl der NN-Vorhersage (Index in PL_FNN_MODELS). Reine
 * Konfiguration; ein Wechsel tauscht nur einen const-Zeiger (0 Extra-CPU/RAM,
 * die Glaettung laeuft weiter -> klickfrei). Bei NN=0 wird der Index nur
 * gespeichert und bleibt wirkungslos. */
void pl_lpc_set_nn_model(PL_Lpc* l, int modelIndex);
int  pl_lpc_get_nn_model(const PL_Lpc* l);

/* Paket D.3: Voiced-Gate fuer die NN-Vorhersage. Bei unvoiced/Stille (0)
 * blendet die NN-Korrektur weich auf die Quell-Huellkurve (Source-k64)
 * zurueck, damit stimmlose Laute (z. B. Beatbox-HiHat) keine halluzinierten
 * Vokal-Resonanzen erhalten. Default 1 (rueckwaertskompatibel). Audio-Thread. */
void pl_lpc_set_nn_voiced(PL_Lpc* l, int voiced);

/*
 * WP-66: Tracking-Hochpass vor dem Forward-Filter.
 *
 * Unterhalb der gepitchten Grundfrequenz liegt keine musikalische Information,
 * sondern nur Korn-Artefakt, Aliasing und Subharmonik. Der Forward-Filter
 * (die "Formant-Roehre") hat dort Resonanzen und blaest diesen Muell auf.
 * Deshalb wird er abgeschnitten, BEVOR er in den Filter geht.
 *
 * `f0OutHz` = gepitchte Ausgangs-Grundfrequenz (Hz). Der Filter setzt seine
 * Grenzfrequenz auf 85 % davon; 0 oder ungueltig schaltet ihn aus. Wird pro
 * Block gesetzt; neue Koeffizienten nur bei relevanter Aenderung.
 */
void pl_lpc_set_tracking_f0(PL_Lpc* l, double f0OutHz);

/*
 * WP-72b: GEMEINSAME KOEFFIZIENTENSCHAETZUNG (einmal statt je Stimme).
 *
 * Alle Stimmen eines Verbunds analysieren dasselbe Eingangssignal und haben
 * (motorabhaengig, nicht faktorenabhaengig) dieselbe Latenz. Die teure
 * Schaetzung - Autokorrelation, Levinson, Glaettung der Reflexions-
 * koeffizienten - ist daher fuer alle Stimmen identisch und laeuft ab hier
 * EINMAL pro Frame und Kanal in einem PL_LpcShared. Der Zeitbezug bleibt
 * erhalten: der gemeinsame Verlauf haelt seine Saetze mit Zeitstempel in einem
 * Ring, jede Stimme greift mit ihrer eigenen Verzoegerung ab.
 *
 * WICHTIG: Gespeichert wird der UNGEDAEMPFTE, geglaettete Satz. Die
 * faktorabhaengige Nachbearbeitung (Bandwidth Expansion gamma, Praegestaerke
 * mix) bleibt pro Stimme und wird erst beim Abgreifen angewendet. Ebenso
 * bleiben Pegelnachfuehrung, Tracking-Hochpass und die Impulsantwort-Stauchung
 * (formantShift) privat je Stimme - eine gestauchte Antwort wird NIE geteilt.
 *
 * PL_Lpc-Instanzen ohne angehaengte gemeinsame Analyse (shared == NULL)
 * schaetzen wie bisher selbst; damit bleiben Einzeltests unabhaengig.
 */
typedef struct PL_LpcShared PL_LpcShared;

PL_LpcShared* pl_lpc_shared_create(int channels, double sampleRate, int maxBlock);
void          pl_lpc_shared_destroy(PL_LpcShared** s);
/* Konfiguration (Control-Thread). Rueckgabe 1 = Erfolg, 0 = Allokation fehlgeschlagen. */
int  pl_lpc_shared_prepare(PL_LpcShared* s, double sampleRate, int channels,
                           int maxBlock);
void pl_lpc_shared_reset(PL_LpcShared* s);
/* Wirksame Ordnung (4 .. PL_LPC_ORDER), nur Schleifengrenzen. */
void pl_lpc_shared_set_order(PL_LpcShared* s, int order);
int  pl_lpc_shared_get_order(const PL_LpcShared* s);
/* Zeitliche Verzoegerung (Samples) aller Stimmen. Dient der Absicherung der
 * Zuordnung Stimme -> Zeitindex; wird beim Abgreifen geprueft. */
void pl_lpc_shared_set_delay(PL_LpcShared* s, int delaySamples);
int  pl_lpc_shared_get_delay(const PL_LpcShared* s);

/* Einmal pro Frame/Kanal aufrufen, solange mindestens eine Stimme die Analyse
 * braucht: schreibt den Eingang (pre-emphasiert) in den Ring und schaetzt bei
 * Faelligkeit neu. Nichts wird allokiert. Audio-Thread. */
void pl_lpc_shared_process(PL_LpcShared* s, const float* const* in,
                           int nChannels, int nSamples);

/* Zeitindex des gemeinsamen Verlaufs (Samples seit Reset). */
long long pl_lpc_shared_time(const PL_LpcShared* s);
/* 1, sobald mindestens ein volles Analysefenster im Ring liegt. */
int  pl_lpc_shared_window_full(const PL_LpcShared* s);
/* 1 = die letzte Schaetzung fand Signal, 0 = still/entartet. */
int  pl_lpc_shared_last_active(const PL_LpcShared* s);

/* WP-103: Cepstrum-geführte LPC-Hüllkurve (glatte log-dB-Cepstrum-Huelle via
 * pl_formant -> |E|^2 -> IRFFT -> Levinson-Durbin -> 64-Tap-Minimalphasen-
 * Filter). Vermeidet Nadelpole und die dadurch noetige globale gamma^k-
 * Aufweitung im Hochton. 0 = Classic LPC (Default, 100 % bit-identisch),
 * 1 = Cepstrum LPC. Kein Alloc/Lock im Audio-Pfad; ueberlebt reset(). */
void pl_lpc_set_cepstrum_enabled(PL_Lpc* l, int enabled);
int  pl_lpc_get_cepstrum_enabled(const PL_Lpc* l);
void pl_lpc_shared_set_cepstrum_enabled(PL_LpcShared* s, int enabled);
int  pl_lpc_shared_get_cepstrum_enabled(const PL_LpcShared* s);

/* WP-111: Nominal centered-whitening lookahead in samples (~6.67 ms = 320 @
 * 48 kHz). Single source of truth used by pl_poly_engine (delay ring +
 * latency reporting) and pl_lpc (centered 68 %-peak short window alignment).
 * Pure math, no alloc. */
int pl_lpc_lookahead_samples(double sampleRate);

/* WP-111: Inform LPC/LpcShared whether centered lookahead is active (0 =
 * 75 %-peak zero-latency window, 1 = 68 %-peak window aligned to +6.67 ms
 * lookahead). Survives reset(). No allocation in audio thread. */
void pl_lpc_set_lookahead_enabled(PL_Lpc* l, int enabled);
int  pl_lpc_get_lookahead_enabled(const PL_Lpc* l);
void pl_lpc_shared_set_lookahead_enabled(PL_LpcShared* s, int enabled);
int  pl_lpc_shared_get_lookahead_enabled(const PL_LpcShared* s);

/* WP-111: Inform PL_LpcShared whether any active voice is pitching downward
 * (factor < 0.995). When 0 (unison / up-pitch), Cepstrum LPC skips the
 * -9 dB low-frequency shelf cap (matching Phase Vocoder). Default 1
 * (down-pitch safe). Audio-thread safe, O(1). */
void pl_lpc_shared_set_allow_low_shelf(PL_LpcShared* s, int allow);

/* Inform PL_LpcShared / PL_Lpc of the external pitch detector's source f0
 * and voicing state for Cepstrum LPC pitch-adaptive geometry and low-shelf
 * placement. Audio-thread safe, O(1), no allocation. Cleared on reset(). */
void pl_lpc_shared_set_source_f0(PL_LpcShared* s, double f0Hz, int voiced);
void pl_lpc_set_source_f0(PL_Lpc* l, double f0Hz, int voiced);

/* Stimme an den gemeinsamen Verlauf anhaengen (shared == NULL loest). */
void pl_lpc_attach_shared(PL_Lpc* l, PL_LpcShared* shared);
/* Verzoegerung dieser Stimme (Samples). Fuer die Zusicherung im Test, dass
 * alle Stimmen denselben Zeitindex abgreifen. */
int  pl_lpc_get_delay(const PL_Lpc* l);

/* 1. Analyse + inverse Filterung: schreibt das Residuum. Audio-Thread. */
void pl_lpc_analyze(PL_Lpc* l, const float* const* in, float* const* residual,
                    int nChannels, int nSamples);

/* 3. Forward-Filterung: Residuum -> Audio mit Klangkoerper. Audio-Thread. */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples);

/* Diagnose: letzter Stabilitaets-/Aktivwert (0 = letzte Analyse war still). */
int pl_lpc_last_active(const PL_Lpc* l);

/* Fix (WP-48): 1, sobald der Analysefenster-Ring mindestens einen vollen
 * Durchlauf (PL_LPC_WIN_SAMPLES) enthaelt. Bis dahin sind die Koeffizienten
 * Identitaet (keine Schaetzung auf halbem Fenster). Audio-Thread, lesend. */
int pl_lpc_window_full(const PL_Lpc* l);

/* Diagnose: aktuelle Praediktor-Koeffizienten a[1..order] kopieren.
 * Rueckgabe = Anzahl kopierter Koeffizienten (maxOrder begrenzt). Nur fuer
 * Tests/Messungen; nicht im Audio-Pfad aufrufen. */
int pl_lpc_debug_coefs(const PL_Lpc* l, double* a, int maxOrder);

/*
 * WP-75: Additiver Ausleser fuer die GEMEINSAME Analyse (PL_LpcShared).
 *
 * Liefert den aktuell geglaetteten Reflexionskoeffizienten-Vektor k[1..order]
 * der gemeinsamen Analyse - also genau die Groesse, die WP-68 ueber ~50 ms
 * glaettet, BEVOR stimmenspezifisch Bandwidth-Expansion und Praegestaerke
 * angewendet werden. Es gibt bisher keinen Ausleser dafuer: pl_lpc_debug_coefs
 * liefert die Praediktor-Koeffizienten a (nicht k) und nur von einer Stimme.
 *
 * `maxOrder` begrenzt die Anzahl kopierter Werte; die ersten `n` Werte landen
 * in k[0..n-1] (k[0] = k_1, ...). Rueckgabe = Anzahl kopierter Werte (0 bei
 * NULL/ungueltigem maxOrder oder noch nicht gefuellter Analyse).
 *
 * Nur fuer Tests/Messungen (Dataset-Generator, WP-75). NICHT im Audio-Pfad
 * aufrufen. Aendert keinen Zustand - das Default-Verhalten bleibt unberuehrt.
 */
int pl_lpc_shared_debug_k(const PL_LpcShared* s, double* k, int maxOrder);

/*
 * WP-75 (Diagnose/UI): geglaettete Ziel-k des neuronalen Formant-Mappings.
 *
 * Liefert die ersten `maxK` Werte aus dem Glaettungszustand des Netzes
 * (k[0] = k_1). Nur sinnvoll, wenn der Build mit PL_ENABLE_FORMANT_NN gebaut
 * wurde; sonst liefert die Funktion 0 und laesst `k` unberuehrt.
 *
 * Nur fuer Tests/Messungen/UI. NICHT im Audio-Pfad aufrufen.
 */
int pl_lpc_nn_k(const PL_Lpc* l, float* k, int maxK);

#ifdef __cplusplus
}
#endif

#endif /* PL_LPC_H_INCLUDED */

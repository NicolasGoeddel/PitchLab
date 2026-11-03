/*
 * PitchLab - Latenz-Nachweis (Regressionsgate, korrigiert im Latenz-Audit)
 *
 * Default (Frame 128, FFT 4096, Oversampling 4): tatsaechliche Gruppenlaufzeit
 * = FRAME + FFT = 128 + 4096 = 4224 Samples (osamp-unabhaengig).
 *
 * KORREKTUR alt -> neu: 3200 -> 4224. Die alte Formel "128 + 4096 - 4096/4"
 * unterschlug stepSize (= FFT/osamp) und meldete 1024 Samples zu wenig; der
 * Host kompensierte entsprechend zu wenig (PDC verschoben). Siehe
 * tests/latency_matrix_test.c (L1) fuer die Messung.
 */

#include <stdio.h>
#include "pitch_shifter_codec.h"

int main(void)
{
    void* h = NULL;
    int latency;

    pitch_shifter_create(&h);
    pitch_shifter_init(h, 48000);
    pitch_shifter_setNumChannels(h, 2);
    pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_4096);
    pitch_shifter_setOSampOption(h, PITCH_SHIFTER_OSAMP_4);
    pitch_shifter_initCodec(h);

    latency = pitch_shifter_getProcessingDelay(h);
    printf("default latency = %d samples\n", latency);

    pitch_shifter_destroy(&h);

    if (latency != 4224) {
        printf("[FAIL] erwartet 4224 (FRAME+FFT), erhalten %d\n", latency);
        return 1;
    }
    printf("[PASS] Latency 4224 (FRAME+FFT) korrekt\n");
    return 0;
}

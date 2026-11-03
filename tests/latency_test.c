/*
 * PitchLab - Latenz-Nachweis (Meilenstein P3/P4 Regressionsgate)
 *
 * Stellt sicher, dass der Analyse-/MIDI-Parallelpfad die Audiolatenz NICHT
 * veraendert: Default (Frame 128, FFT 4096, Oversampling 4) muss exakt
 * 3200 Samples betragen (128 + 4096 - 4096/4).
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

    if (latency != 3200) {
        printf("[FAIL] erwartet 3200, erhalten %d\n", latency);
        return 1;
    }
    printf("[PASS] Latency 3200 unveraendert\n");
    return 0;
}

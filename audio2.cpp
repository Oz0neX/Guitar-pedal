#include <stdio.h>
#include <string.h>
#include <math.h>
#include <pigpiod_if2.h>
#include "portaudio.h"

// --- Config ---
#define SAMPLE_RATE         (44100)
#define PA_SAMPLE_TYPE      paFloat32
#define FRAMES_PER_BUFFER   (64)
#define GPIO_BTN1  23   // Toggle Reverb
#define GPIO_BTN2  24   // Toggle Fuzz
#define GPIO_BTN3  16   // Toggle Low-Pass Filter (DSP effect)

typedef float SAMPLE;

#define DELAY_SAMPLES ((int)(SAMPLE_RATE * 0.3f))
static SAMPLE gDelayBuffer[DELAY_SAMPLES] = {0};
static int gDelayWriteIndex = 0;

// Low-pass filter state (simple one-pole IIR filter)
static SAMPLE gFilterState = 0.0f;
#define FILTER_COEFF 0.15f  // Lower = more filtering (darker sound)

// --- Global Variables ---
int reverb_active = 1;    // Toggle state for reverb
int fuzz_active = 0;      // Toggle state for fuzz
int filter_active = 0;    // Toggle state for low-pass filter
int pi_handle = -1;
int count = 0;

// Button state tracking for debouncing
int last_btn1_state = 1;
int last_btn2_state = 1;
int last_btn3_state = 1;

// --- Non-linear amplifier (recursive cubic) ---
float RecursiveCA(float input, int strength)
{
    float output, temp, originalInput;
    originalInput = input;
    if(input < 0.001f) {
        temp = input + 1.0f;
        output = 0;
    } else {
        for(int i = 0; i < strength; ++i) {
            temp = input - 1.0f;
            output = (temp*temp*temp) + 1.0f;
            input = output;
        }
    }
    if(count % 1000 == 0) {
        printf("\rIn: %f | Out: %f | R:%d F:%d LP:%d \t\t", 
               originalInput, output, reverb_active, fuzz_active, filter_active);
        count = 1;
    } else {
        count++;
    }
    return output;
}

#define FUZZ(x) RecursiveCA(x, 6)

// Simple one-pole low-pass filter (IIR)
float LowPassFilter(float input)
{
    gFilterState = gFilterState + FILTER_COEFF * (input - gFilterState);
    return gFilterState;
}

// --- PortAudio callback ---
static int audioCallback(const void* inputBuffer, void* outputBuffer,
                         unsigned long framesPerBuffer,
                         const PaStreamCallbackTimeInfo* timeInfo,
                         PaStreamCallbackFlags statusFlags,
                         void* userData)
{
    SAMPLE* out = (SAMPLE*)outputBuffer;
    const SAMPLE* in = (const SAMPLE*)inputBuffer;
    unsigned int i;

    (void) timeInfo;
    (void) statusFlags;
    (void) userData;

    // --- Read buttons and toggle states (with simple debouncing) ---
    if(pi_handle >= 0) {
        int btn1 = gpio_read(pi_handle, GPIO_BTN1);
        int btn2 = gpio_read(pi_handle, GPIO_BTN2);
        int btn3 = gpio_read(pi_handle, GPIO_BTN3);
        
        // Toggle reverb on button press (falling edge detection)
        if(btn1 == 0 && last_btn1_state == 1) {
            reverb_active = !reverb_active;
            printf("\nReverb: %s\n", reverb_active ? "ON" : "OFF");
        }
        last_btn1_state = btn1;
        
        // Toggle fuzz on button press (falling edge detection)
        if(btn2 == 0 && last_btn2_state == 1) {
            fuzz_active = !fuzz_active;
            printf("\nFuzz: %s\n", fuzz_active ? "ON" : "OFF");
        }
        last_btn2_state = btn2;
        
        // Toggle low-pass filter on button press (falling edge detection)
        if(btn3 == 0 && last_btn3_state == 1) {
            filter_active = !filter_active;
            printf("\nLow-Pass Filter: %s\n", filter_active ? "ON" : "OFF");
        }
        last_btn3_state = btn3;
    }

    if(inputBuffer == NULL) {
        for(i=0; i<framesPerBuffer; i++) {
            *out++ = 0;
        }
    } else {
        for(i=0; i<framesPerBuffer; i++) {
            SAMPLE sample = *in++;
            SAMPLE output_sample = sample;

            // Apply reverb if active
            if(reverb_active) {
                int delay_read_index = (gDelayWriteIndex + DELAY_SAMPLES - DELAY_SAMPLES) % DELAY_SAMPLES;
                SAMPLE delayed_sample = gDelayBuffer[delay_read_index];
                output_sample = sample + (delayed_sample * 0.4f);
                gDelayBuffer[gDelayWriteIndex] = output_sample;
                gDelayWriteIndex = (gDelayWriteIndex + 1) % DELAY_SAMPLES;
                output_sample *= 9.0f;
            }

            // Apply fuzz if active
            if(fuzz_active) {
                output_sample = FUZZ(output_sample)*0.2f;
            }

            // Apply low-pass filter if active (DSP effect - removes high frequencies)
            if(filter_active) {
                output_sample = LowPassFilter(output_sample);
            }

	    if(!fuzz_active && !reverb_active) {
		output_sample *= 9.0f;
	    }

            *out++ = output_sample;
        }
    }

    return paContinue;
}

// --- Main ---
int main(void)
{
    // Connect to pigpiod daemon
    pi_handle = pigpio_start(NULL, NULL);
    if(pi_handle < 0) {
        fprintf(stderr, "Failed to connect to pigpiod daemon\n");
        return 1;
    }

    // Set GPIOs as input with pull-up resistors
    set_mode(pi_handle, GPIO_BTN1, PI_INPUT);
    set_pull_up_down(pi_handle, GPIO_BTN1, PI_PUD_UP);
    set_mode(pi_handle, GPIO_BTN2, PI_INPUT);
    set_pull_up_down(pi_handle, GPIO_BTN2, PI_PUD_UP);
    set_mode(pi_handle, GPIO_BTN3, PI_INPUT);
    set_pull_up_down(pi_handle, GPIO_BTN3, PI_PUD_UP);

    PaStreamParameters inputParameters, outputParameters;
    PaStream* stream;
    PaError err;

    err = Pa_Initialize();
    if(err != paNoError) goto error;

    inputParameters.device = 4;//Pa_GetDefaultInputDevice();
    if(inputParameters.device == paNoDevice) {
        fprintf(stderr, "Error: No default input device.\n");
        goto error;
    }
    inputParameters.channelCount = 1;
    inputParameters.sampleFormat = PA_SAMPLE_TYPE;
    inputParameters.suggestedLatency = Pa_GetDeviceInfo(inputParameters.device)->defaultLowInputLatency;
    inputParameters.hostApiSpecificStreamInfo = NULL;

    outputParameters.device = 4;//Pa_GetDefaultOutputDevice();
    if(outputParameters.device == paNoDevice) {
        fprintf(stderr, "Error: No default output device.\n");
        goto error;
    }
    outputParameters.channelCount = 1;
    outputParameters.sampleFormat = PA_SAMPLE_TYPE;
    outputParameters.suggestedLatency = Pa_GetDeviceInfo(outputParameters.device)->defaultLowOutputLatency;
    outputParameters.hostApiSpecificStreamInfo = NULL;

    err = Pa_OpenStream(&stream,
                        &inputParameters,
                        &outputParameters,
                        SAMPLE_RATE,
                        FRAMES_PER_BUFFER,
                        0,
                        audioCallback,
                        NULL);
    if(err != paNoError) goto error;

    err = Pa_StartStream(stream);
    if(err != paNoError) goto error;

    printf("Running audio. Press Ctrl+C to exit.\n");
    printf("BTN1 (GPIO23) = Toggle Reverb (Currently: %s)\n", reverb_active ? "ON" : "OFF");
    printf("BTN2 (GPIO24) = Toggle Fuzz (Currently: %s)\n", fuzz_active ? "ON" : "OFF");
    printf("BTN3 (GPIO16) = Toggle Low-Pass Filter (Currently: %s)\n", filter_active ? "ON" : "OFF");
    printf("\nEffects can be combined! Try pressing multiple buttons.\n\n");

    // Keep program running indefinitely
    while(1) Pa_Sleep(1000);

    err = Pa_CloseStream(stream);
    if(err != paNoError) goto error;

    Pa_Terminate();
    pigpio_stop(pi_handle);
    return 0;

error:
    Pa_Terminate();
    pigpio_stop(pi_handle);
    fprintf(stderr, "An error occurred while using PortAudio\n");
    fprintf(stderr, "Error number: %d\n", err);
    fprintf(stderr, "Error message: %s\n", Pa_GetErrorText(err));
    return -1;
}

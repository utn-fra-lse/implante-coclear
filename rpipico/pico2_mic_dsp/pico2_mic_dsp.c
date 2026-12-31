#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "pico/multicore.h"
#include "pico/util/queue.h"
#include "hardware/adc.h"
#include "hardware/dma.h"
#include "hardware/pwm.h"
#include "hardware/sync.h"

#include "utils.h"
#include "arm_math.h"
#include "dsp.h"
#include "trama.h"
#include "pio_tx.h"

// #define PICO_DEFAULT_LED_PIN    10

queue_t queue;
queue_t queue_usb;

// #define __MEASURE_FFT_TIME__
#define MOCK_USB_DATA 0

// Modos de entrada de pico2_mic_dsp:
//   MODE_MIC_ADC   = micrófono real (ADC + DMA + DSP + PIO + USB FFT)
//   MODE_PIO_DUMMY = tramas dummy incrementales (+/-) por PIO para test de LEDs
//   MODE_USB_AUDIO = audio PCM int16 a 16 kHz desde PC por USB + DSP + PIO
#define MODE_MIC_ADC    0
#define MODE_PIO_DUMMY  1
#define MODE_USB_AUDIO  2

#ifndef INPUT_MODE
#define INPUT_MODE MODE_USB_AUDIO
#endif

// Espaciado entre electrodos por PIO (8 x 2000 us = 16 ms = 1 bloque de 256 muestras a 16 kHz)
#define PIO_CHANNEL_INTERVAL_US 2000u
// Channel 0 is GPIO26
#define CAPTURE_CHANNEL 0

#define PIN_PWM_TEST1 28
#define PIN_PWM_TEST2 4

//#define TIME_TO_SEND_DATA_US 10000

#define N_DATA_BUFFERS 3U
#define DMA_BLOCK_SIZE (FFT_SIZE / 2)

#define TX_GPIO 2

#define GPIO_LATENCIA
#define OSC_GPIO_PIN 5

#if INPUT_MODE == MODE_USB_AUDIO
static int16_t usb_audio_buffers[N_DATA_BUFFERS][DMA_BLOCK_SIZE];
#else
static uint16_t raw_buffers[N_DATA_BUFFERS][MAX_RAW_DMA_BLOCK_SIZE];
uint16_t * buffers[N_DATA_BUFFERS] = {
    raw_buffers[0],
    raw_buffers[1],
    raw_buffers[2]
};
#endif
volatile uint8_t write_index = 0;
volatile uint8_t read_index = 0;
volatile bool adc_running = false;
volatile bool is_reconfiguring = false;
volatile uint16_t current_raw_dma_block_size = RAW_DMA_BLOCK_SIZE;
uint16_t out_data[N_FILTERS];

// Mensaje encolado hacia el Core 0 vía queue_usb: agrupa en un solo puntero la FFT cruda
// (ping-pongeada, ver core_comm_buffers en core1_fft) y una copia por valor de out_data
// tomada en el mismo frame, para que ambos viajen sincronizados en el mismo paquete USB.
typedef struct {
    float32_t *fft_data;
    uint16_t   band_energies[N_FILTERS];
} usb_frame_msg_t;

uint dma_chan_a;
uint dma_chan_b;

void core0_communication();
void core1_fft();
void core1_send_samples();
void init_adc_clkdiv(uint16_t adc_clk_khz);
void init_dma_with_irq(uint dma_chan);


#if INPUT_MODE == MODE_MIC_ADC
void dma_irq0_handler(void) {
    if (dma_hw->ints0 & (1u << dma_chan_a)) {
        dma_hw->ints0 = 1u << dma_chan_a; // Clear interrupt
        write_index = (write_index + 1) % N_DATA_BUFFERS;
        uint8_t next_buffer = (write_index + 1) % N_DATA_BUFFERS;
        dma_channel_set_write_addr(dma_chan_a, buffers[next_buffer], false);
        dma_channel_set_trans_count(dma_chan_a, current_raw_dma_block_size, false);
    }
    
    if (dma_hw->ints0 & (1u << dma_chan_b)) {
        dma_hw->ints0 = 1u << dma_chan_b; // Clear interrupt
        write_index = (write_index + 1) % N_DATA_BUFFERS;
        uint8_t next_buffer = (write_index + 1) % N_DATA_BUFFERS;
        dma_channel_set_write_addr(dma_chan_b, buffers[next_buffer], false);
        dma_channel_set_trans_count(dma_chan_b, current_raw_dma_block_size, false);
    }
}
#endif

#if INPUT_MODE == MODE_PIO_DUMMY
static void run_pio_dummy_test(void) {
    static const int16_t amps[N_FILTERS] = { 64, 128, 192, 256, 320, 384, 448, 511 };
    bool negative_pass = false;

    while (true) {
        for (uint8_t i = 0; i < N_FILTERS; i++) {
            int16_t amp = negative_pass ? (int16_t)-amps[i] : amps[i];
            uint16_t trama = trama_b_generate_signed(i, amp);
            pio_tx_send_frame(trama);
            if (stdio_usb_connected()) {
                printf("[TX PIO] E%u | amp=%+d | trama=0x%04X\n", i, amp, trama);
            }
            gpio_put(PICO_DEFAULT_LED_PIN, !gpio_get(PICO_DEFAULT_LED_PIN));
            sleep_ms(1000);
        }
        negative_pass = !negative_pass;
    }
}
#endif

int main()
{
    stdio_init_all();

    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    gpio_put(PICO_DEFAULT_LED_PIN, 0);

#if INPUT_MODE == MODE_PIO_DUMMY
    pio_tx_init(TX_GPIO);
    run_pio_dummy_test();
#endif

    stdio_set_translate_crlf(&stdio_usb, false); // Apagar inyección CRLF (crucial para binario)

#if INPUT_MODE == MODE_MIC_ADC
    // Set up the DMA to start transferring data as soon as it appears in FIFO
    init_adc_clkdiv((uint16_t) (ADC_CLK_HZ / 1000));
    dma_chan_a = dma_claim_unused_channel(true);
    dma_chan_b = dma_claim_unused_channel(true);
    init_dma_with_irq(dma_chan_a);
#endif
    
    // Inicializar colas ANTES de lanzar el core 1 para evitar race conditions
    queue_init(&queue_usb, sizeof(usb_frame_msg_t *), 2);
    queue_init(&queue, sizeof(uint16_t) * N_FILTERS, 2);
    
    // Start core1
    multicore_launch_core1(core1_fft);
    // multicore_launch_core1(core1_send_samples);

#ifdef TRIG_GPIO
    // GPIO para ayudar al trigger del osciloscopio
    gpio_init(TRIG_GPIO);
    gpio_set_dir(TRIG_GPIO, true);
    gpio_put(TRIG_GPIO, false);
#endif

#ifdef GPIO_LATENCIA
    // GPIO para medir la latencia del sistema con el osciloscopio
    gpio_init(OSC_GPIO_PIN);
    gpio_set_dir(OSC_GPIO_PIN, true);
    gpio_put(OSC_GPIO_PIN, false);
#endif

    // Habilito transmisor por PIO
    pio_tx_init(TX_GPIO);

    core0_communication();
}


#if INPUT_MODE == MODE_MIC_ADC
void init_adc_clkdiv(uint16_t adc_clk_khz) {
    // Init GPIO for analogue use: hi-Z, no pulls, disable digital input buffer.
    adc_gpio_init(26 + CAPTURE_CHANNEL);
    adc_init();
    adc_select_input(CAPTURE_CHANNEL);
    adc_fifo_setup(
        true,    // Write each completed conversion to the sample FIFO
        true,    // Enable DMA data request (DREQ)
        1,       // DREQ (and IRQ) asserted when at least 1 sample present
        false,   // We won't see the ERR bit because of 8 bit reads; disable.
        false    // Do not shift to 8 bits, keep 12-bit values padded to 16 bits
    );
    adc_fifo_drain();
    
    // El timer del ADC de la Pico calcula periodos de (1 + clkdiv) ciclos a 48 MHz.
    float div_val = (48000.0f / (float)adc_clk_khz) - 1.0f;
    if (div_val < 0.0f) div_val = 0.0f;
    adc_set_clkdiv(div_val);
}

void init_dma_with_irq(uint dummy) {
    dma_channel_config cfg_a = dma_channel_get_default_config(dma_chan_a);
    channel_config_set_transfer_data_size(&cfg_a, DMA_SIZE_16);
    channel_config_set_read_increment(&cfg_a, false);
    channel_config_set_write_increment(&cfg_a, true);
    channel_config_set_dreq(&cfg_a, DREQ_ADC);
    channel_config_set_chain_to(&cfg_a, dma_chan_b); // CHAIN A -> B

    dma_channel_config cfg_b = dma_channel_get_default_config(dma_chan_b);
    channel_config_set_transfer_data_size(&cfg_b, DMA_SIZE_16);
    channel_config_set_read_increment(&cfg_b, false);
    channel_config_set_write_increment(&cfg_b, true);
    channel_config_set_dreq(&cfg_b, DREQ_ADC);
    channel_config_set_chain_to(&cfg_b, dma_chan_a); // CHAIN B -> A

    dma_channel_set_irq0_enabled(dma_chan_a, true);
    dma_channel_set_irq0_enabled(dma_chan_b, true);
    irq_set_exclusive_handler(DMA_IRQ_0, dma_irq0_handler);
    irq_set_enabled(DMA_IRQ_0, true);

    adc_run(true);
    adc_running = true;

    // Configurar B sin iniciar (listo para cuando A termine)
    dma_channel_configure(dma_chan_b, &cfg_b, buffers[1], &adc_hw->fifo, current_raw_dma_block_size, false);
    
    // Iniciar A
    dma_channel_configure(dma_chan_a, &cfg_a, buffers[0], &adc_hw->fifo, current_raw_dma_block_size, true);
}

void change_sample_rate(uint32_t fs) {
    const dsp_preset_t *preset = dsp_get_preset(fs);
    if (!preset) return;
    
    // 1. Marcar reconfiguración y detener ADC
    is_reconfiguring = true;
    adc_run(false);
    adc_running = false;
    
    // 2. Deshabilitar IRQs y abortar transferencias DMA activas
    irq_set_enabled(DMA_IRQ_0, false);
    dma_channel_abort(dma_chan_a);
    dma_channel_abort(dma_chan_b);
    dma_hw->ints0 = (1u << dma_chan_a) | (1u << dma_chan_b);
    adc_fifo_drain();
    
    // 3. Resetear índices de buffers y vaciar colas inter-core
    write_index = 0;
    read_index = 0;
    
    usb_frame_msg_t *dummy_usb_msg;
    while (queue_try_remove(&queue_usb, &dummy_usb_msg));
    uint16_t dummy_trama_data[N_FILTERS];
    while (queue_try_remove(&queue, dummy_trama_data));
    
    // 4. Configurar nuevo reloj ADC y parámetros DSP / DMA
    float div_val = (48000000.0f / ((float)preset->adc_clk_khz * 1000.0f)) - 1.0f;
    if (div_val < 0.0f) div_val = 0.0f;
    adc_set_clkdiv(div_val);
    
    dsp_set_sample_rate(preset->sample_rate);
    current_raw_dma_block_size = (FFT_SIZE / 2) * preset->oversampling_factor;
    
    // 5. Re-inicializar configuraciones DMA
    dma_channel_config cfg_a = dma_channel_get_default_config(dma_chan_a);
    channel_config_set_transfer_data_size(&cfg_a, DMA_SIZE_16);
    channel_config_set_read_increment(&cfg_a, false);
    channel_config_set_write_increment(&cfg_a, true);
    channel_config_set_dreq(&cfg_a, DREQ_ADC);
    channel_config_set_chain_to(&cfg_a, dma_chan_b);

    dma_channel_config cfg_b = dma_channel_get_default_config(dma_chan_b);
    channel_config_set_transfer_data_size(&cfg_b, DMA_SIZE_16);
    channel_config_set_read_increment(&cfg_b, false);
    channel_config_set_write_increment(&cfg_b, true);
    channel_config_set_dreq(&cfg_b, DREQ_ADC);
    channel_config_set_chain_to(&cfg_b, dma_chan_a);

    dma_channel_configure(dma_chan_b, &cfg_b, buffers[1], &adc_hw->fifo, current_raw_dma_block_size, false);
    dma_channel_configure(dma_chan_a, &cfg_a, buffers[0], &adc_hw->fifo, current_raw_dma_block_size, true);
    
    // 6. Re-habilitar IRQ y encender ADC
    irq_set_enabled(DMA_IRQ_0, true);
    adc_run(true);
    adc_running = true;
    is_reconfiguring = false;
}

static void parse_cmd_and_change_fs(const char *buf) {
    char lower[64];
    uint8_t i = 0;
    while (buf[i] && i < 63) {
        lower[i] = (buf[i] >= 'A' && buf[i] <= 'Z') ? (buf[i] + 32) : buf[i];
        i++;
    }
    lower[i] = '\0';
    
    if (strstr(lower, "set") || strstr(lower, "fs")) {
        char *p = lower;
        while (*p && (*p < '0' || *p > '9')) p++;
        if (*p >= '0' && *p <= '9') {
            uint32_t new_fs = (uint32_t)atoi(p);
            if (new_fs > 0) {
                change_sample_rate(new_fs);
            }
        }
    }
}
#endif

void core0_communication(){

#if INPUT_MODE == MODE_MIC_ADC
    usb_frame_msg_t *rx_frame_msg = NULL;
    fft_usb_packet_t usb_packet;
    static char cmd_buf[32];
    static uint8_t cmd_idx = 0;
#elif INPUT_MODE == MODE_USB_AUDIO
    enum { RX_SYNC_0, RX_SYNC_1, RX_PAYLOAD } rx_state = RX_SYNC_0;
    uint16_t rx_pos = 0;
    uint32_t rx_blocks = 0;
    const uint16_t payload_bytes = DMA_BLOCK_SIZE * sizeof(int16_t);
#endif
    
    uint16_t pending_trama_data[N_FILTERS];
    bool pio_active = false;
    uint8_t pio_ch_idx = 0;
    bool pio_neg_phase = false;
    uint32_t next_pio_tx_us = 0;

    while(true) {
#if INPUT_MODE == MODE_USB_AUDIO
        if (stdio_usb_connected()) {
            int c;
            while ((c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT) {
                uint8_t b = (uint8_t)c;
                if (rx_state == RX_SYNC_0) {
                    if (b == 0xAAu) rx_state = RX_SYNC_1;
                } else if (rx_state == RX_SYNC_1) {
                    if (b == 0x55u) {
                        rx_pos = 0;
                        rx_state = RX_PAYLOAD;
                    } else if (b != 0xAAu) {
                        rx_state = RX_SYNC_0;
                    }
                } else {
                    uint8_t *dst = (uint8_t *)usb_audio_buffers[write_index];
                    dst[rx_pos++] = b;
                    if (rx_pos >= payload_bytes) {
                        uint8_t next_w = (uint8_t)((write_index + 1u) % N_DATA_BUFFERS);
                        if (next_w != read_index) {
                            __dmb();
                            write_index = next_w;
                        }
                        if ((++rx_blocks & 31u) == 0u) {
                            gpio_put(PICO_DEFAULT_LED_PIN, !gpio_get(PICO_DEFAULT_LED_PIN));
                        }
                        rx_pos = 0;
                        rx_state = RX_SYNC_0;
                    }
                }
            }
        } else {
            rx_state = RX_SYNC_0;
            rx_pos = 0;
        }
#elif INPUT_MODE == MODE_MIC_ADC
        if (stdio_usb_connected()) {
            int c = getchar_timeout_us(0);
            if (c != PICO_ERROR_TIMEOUT) {
                if (c == '\n' || c == '\r') {
                    if (cmd_idx > 0) {
                        cmd_buf[cmd_idx] = '\0';
                        parse_cmd_and_change_fs(cmd_buf);
                    }
                    cmd_idx = 0;
                } else if (cmd_idx < sizeof(cmd_buf) - 1) {
                    cmd_buf[cmd_idx++] = (char)c;
                }
            }
        } else {
            cmd_idx = 0;
        }
#endif
        
        // Al llegar un nuevo bloque de 8 bandas desde Core 1, alternar fase bifásica
        // y programar el envío espaciado (1 electrodo cada 2 ms = 16 ms totales)
        if (queue_try_remove(&queue, pending_trama_data)) {
            pio_neg_phase = !pio_neg_phase;
            pio_ch_idx = 0;
            pio_active = true;
            next_pio_tx_us = time_us_32();
        }

        if (pio_active && (int32_t)(time_us_32() - next_pio_tx_us) >= 0) {
            int16_t mag = (int16_t)(pending_trama_data[pio_ch_idx] >> 7);
            int16_t amp_signed = pio_neg_phase ? (int16_t)-mag : mag;
            uint16_t electrode_data = trama_b_generate_signed(pio_ch_idx, amp_signed);
            pio_tx_send_frame(electrode_data);
            pio_ch_idx++;
            next_pio_tx_us += PIO_CHANNEL_INTERVAL_US;
            if (pio_ch_idx >= N_FILTERS) {
                pio_active = false;
            }
        }

#if INPUT_MODE == MODE_MIC_ADC
        if(queue_try_remove(&queue_usb, &rx_frame_msg)) {
            // Formateo de los datos en el Core 0
            usb_packet.sync[0] = 0xAA;
            usb_packet.sync[1] = 0x55;
            usb_packet.sample_rate = dsp_get_current_sample_rate();
            usb_packet.num_bins = FFT_SIZE / 2;

#if MOCK_USB_DATA
            // Generar un patrón lineal simple para verificar
            for (uint16_t i = 0; i < FFT_SIZE / 2; i++) {
                usb_packet.real_part[i] = (float)i;
                usb_packet.imag_part[i] = (float)((FFT_SIZE / 2) - i);
            }
            memset(usb_packet.band_energies, 0, sizeof(usb_packet.band_energies));
#else
            // Dividir el array complejo en real e imaginario
            split_complex_array(rx_frame_msg->fft_data, usb_packet.real_part, usb_packet.imag_part, FFT_SIZE / 2);
            // Energías por banda calculadas en el Core 1 (dsp_compute_estimulos), para validación en PC
            memcpy(usb_packet.band_energies, rx_frame_msg->band_energies, sizeof(usb_packet.band_energies));
#endif
            send_fft_data_usb(&usb_packet);
        }
#endif
    }
}

void core1_fft() {
    uint8_t comm_index = 0;
    static float32_t core_comm_buffers[2][FFT_SIZE];
#if INPUT_MODE == MODE_MIC_ADC
    static usb_frame_msg_t usb_frame_msgs[2]; // ping-pong, mismo índice que core_comm_buffers
#endif
    static float32_t new_samples[DMA_BLOCK_SIZE];
    static float32_t sliding_window[FFT_SIZE];
    static float32_t fft_input[FFT_SIZE];
    static float32_t magnitudes[FFT_SIZE / 2];
    
    for(int i = 0; i < FFT_SIZE; i++) sliding_window[i] = 0.0f;
    
#if defined(TIME_TO_SEND_DATA_US) && (INPUT_MODE == MODE_MIC_ADC)
    uint32_t last_time = time_us_32();
#endif

    init_filters(); // Initialize the IIR filter instance (16 kHz por defecto)
    // FFT instance
    arm_rfft_fast_instance_f32 fft_instance;
    arm_status status = arm_rfft_fast_init_f32(&fft_instance, FFT_SIZE);
    while (status != ARM_MATH_SUCCESS) {
        gpio_put(PICO_DEFAULT_LED_PIN, 1);
        sleep_ms(1000);
        status = arm_rfft_fast_init_f32(&fft_instance, FFT_SIZE);
    }

    while (true) {
#if INPUT_MODE == MODE_USB_AUDIO
        while (write_index == read_index) {
            __nop();
        }
        __dmb();
#else
        while(write_index == read_index || is_reconfiguring || !adc_running) {
            __nop();
        }
#endif
        #ifdef __MEASURE_FFT_TIME__
        absolute_time_t start_time = get_absolute_time();
        #endif
#if INPUT_MODE == MODE_USB_AUDIO
        for (uint16_t i = 0; i < DMA_BLOCK_SIZE; ++i) {
            new_samples[i] = (float32_t)usb_audio_buffers[read_index][i] / 32768.0f;
        }
#else
        dsp_decimate_and_normalize(buffers[read_index], new_samples, DMA_BLOCK_SIZE, dsp_get_current_oversampling());
#endif
        
        arm_biquad_cascade_df1_f32(&IIR_HPF_input_instance, new_samples, new_samples, DMA_BLOCK_SIZE);
        arm_biquad_cascade_df1_f32(&IIR_LPF_input_instance, new_samples, new_samples, DMA_BLOCK_SIZE);

        for (uint16_t i = 0; i < DMA_BLOCK_SIZE; ++i) {
            sliding_window[i] = sliding_window[i + DMA_BLOCK_SIZE];
            sliding_window[i + DMA_BLOCK_SIZE] = new_samples[i];
        }

        for (uint16_t i = 0; i < FFT_SIZE; ++i) {
            fft_input[i] = sliding_window[i];
        }

        window(fft_input, FFT_SIZE);

        float32_t *current_fft_out = core_comm_buffers[comm_index];
        arm_rfft_fast_f32(&fft_instance, fft_input, current_fft_out, 0);

        // Desempaquetar DC y eliminar Nyquist para que arm_cmplx_mag_f32 funcione bien
        dsp_unpack_cmsis_fft(current_fft_out);
        
        // Compute magnitudes
        arm_cmplx_mag_f32(current_fft_out, magnitudes, FFT_SIZE / 2);
    
        #ifdef __MEASURE_FFT_TIME__
        int64_t elapsed_time = absolute_time_diff_us(start_time, get_absolute_time());
        printf("Tiempo de procesamiento: %lld us\n", elapsed_time);
        #endif

        dsp_compute_estimulos(magnitudes, out_data);
        queue_try_add(&queue, out_data);

#if INPUT_MODE == MODE_MIC_ADC
        // Enviar la FFT cruda junto con las energías por banda del mismo frame, en un solo
        // mensaje, a través de la cola hacia el Core 0 (que arma y manda el paquete USB).
        usb_frame_msgs[comm_index].fft_data = current_fft_out;
        memcpy(usb_frame_msgs[comm_index].band_energies, out_data, sizeof(out_data));
        usb_frame_msg_t *msg_ptr = &usb_frame_msgs[comm_index];
        #ifdef TIME_TO_SEND_DATA_US
        if(time_us_32() - last_time > TIME_TO_SEND_DATA_US){
            queue_try_add(&queue_usb, &msg_ptr);
            last_time = time_us_32();
        }
        #else
        queue_try_add(&queue_usb, &msg_ptr);
        #endif
#endif
        #ifdef GPIO_LATENCIA
        gpio_put(OSC_GPIO_PIN, !gpio_get(OSC_GPIO_PIN));
        #endif
        // Intercambiar buffer para el próximo frame
        comm_index = (comm_index + 1) % 2;
        read_index = (read_index + 1) % N_DATA_BUFFERS;
    }
}

#ifdef __MEASURE_FFT_TIME__
void core1_send_samples(void) {
    while (true) {
        if(write_index == read_index && adc_running) {
            sleep_ms(5); // Wait for data to be available
            continue;
        }

        // Header para marcar el inicio del paquete
        putchar_raw(0xAA);
        putchar_raw(0x55);

        // Enviar datos crudos
        fwrite(buffers[read_index], sizeof(uint16_t), DMA_BLOCK_SIZE, stdout);
        fflush(stdout);

        read_index = (read_index + 1) % N_DATA_BUFFERS;
        if (!adc_running) {
            adc_running = true;
            adc_run(true);
        }
    }
}
#endif
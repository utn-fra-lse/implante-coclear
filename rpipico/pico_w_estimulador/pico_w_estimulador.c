#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "hardware/spi.h"
#include "hardware/i2c.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"
#include "pico/cyw43_arch.h"
#include "mcp4725.h"
#include "init.h"
#include "pwm_capture.pio.h"
#include "pico/util/queue.h"
#include "api_rest.h"
#include "pico/sync.h"

// Optimizacion baja para que no se ignoren las variables en el debugger
#pragma GCC optimize("O0")

// Clock para el PIO (12 MHz -> 1 tick de 2 ciclos = 1/6 us = 0.1667 us)
#define PIO_CLK_KHZ         12000.0f
// Umbrales enteros en ticks (evita float por software en ISR):
// Bit 0 (~3.0 us -> ~18 ticks):   7..22 ticks (1.17..3.67 us)
// Sync  (~4.5 us -> ~27 ticks):  23..30 ticks (3.83..5.00 us)
// Bit 1 (~6.0 us -> ~36 ticks):  31..51 ticks (5.17..8.50 us)
#define PIO_TICKS_MIN_ZERO  7u
#define PIO_TICKS_MAX_ZERO  22u
#define PIO_TICKS_MAX_SYNC  30u
#define PIO_TICKS_MAX_ONE   51u
#define PIN_TRAMA_IN 2

// Level shifter defines
#define PIN_STORAGE_CLK 0
#define PIN_CLEAR 1
#define PIN_OUT_EN 4

// PWM
#define PWM_WRAP 5000
#define PWM_DEADTIME_TICKS 200 // 10000 ticks = 1mS
#define PIN_PWM_UP 7
#define PIN_PWM_EN 8
#define PIN_PWM_DOWN 9

// SPI Defines
#define SPI_DATA_BITS 16
#define SPI_PORT spi0
#define PIN_SCK  6
#define PIN_MOSI 3

// I2C defines
#define PIN_PUENTE_3v3 11
#define I2C_PORT i2c0
#define I2C_SDA 12
#define I2C_SCL 13
#define I2C_ADDR_MCP4725_1 0x60
#define I2C_ADDR_MCP4725_2 0x61

// Cola para compartir datos entre interrupcion y main
queue_t g_queue;

// Variable global para poder accederla desde la interrupción
pwm_complementary_config_t g_pwm_config;

volatile bool flag_apagar_dacs = false;
static uint32_t g_pio_rx_sm = 0;
volatile uint32_t g_pio_pulse_count = 0;
volatile uint32_t g_pio_drop_count = 0;

/**
 * @brief Handler de interrupcion por dato en el FIFO RX del PIO.
 * Corre desde SRAM con comparaciones enteras puras (~0.2 us/bit) para
 * evitar desbordes del FIFO ante actividad Wi-Fi/HTTP o cache XIP fria.
 */
static void __not_in_flash_func(pio_irq_handler)(void) __attribute__((optimize("O2")));
static void __not_in_flash_func(pio_irq_handler)(void) {
    static uint32_t ticks_index = 0;
    static uint16_t data = 0;
    static uint32_t last_pulse_us = 0;

    // Detectar si hubo overflow de hardware en el FIFO RX (push noblock con FIFO lleno)
    uint32_t rxstall_mask = 1u << (PIO_FDEBUG_RXSTALL_LSB + g_pio_rx_sm);
    if (pio0->fdebug & rxstall_mask) {
        pio0->fdebug = rxstall_mask;
        g_pio_drop_count++;
        ticks_index = 0;
        data = 0;
    }

    uint32_t now_us = timer_hw->timerawl;
    if (last_pulse_us != 0 && (uint32_t)(now_us - last_pulse_us) > 100u) {
        if (ticks_index != 0) {
            g_pio_drop_count++;
        }
        ticks_index = 0;
        data = 0;
    }

    uint32_t rxempty_mask = 1u << (PIO_FSTAT_RXEMPTY_LSB + g_pio_rx_sm);
    while ((pio0->fstat & rxempty_mask) == 0u) {
        uint32_t x = ~pio0->rxf[g_pio_rx_sm];
        last_pulse_us = timer_hw->timerawl;
        g_pio_pulse_count++;

        if (x > PIO_TICKS_MAX_SYNC && x <= PIO_TICKS_MAX_ONE) {
            // Bit 1 (~6.0 us)
            data |= (uint16_t)(1u << (15u - ticks_index++));
        } else if (x > PIO_TICKS_MAX_ZERO && x <= PIO_TICKS_MAX_SYNC) {
            // Pulso de sincronismo (~4.5 us): reinicia trama
            if (ticks_index != 0) {
                g_pio_drop_count++;
            }
            ticks_index = 0;
            data = 0;
            continue;
        } else if (x >= PIO_TICKS_MIN_ZERO && x <= PIO_TICKS_MAX_ZERO) {
            // Bit 0 (~3.0 us)
            ticks_index++;
        } else {
            // Pulso fuera de rango (ruido): descartar trama parcial
            g_pio_drop_count++;
            ticks_index = 0;
            data = 0;
            continue;
        }

        if (ticks_index == 16u) {
            ticks_index = 0;
            if (current_source == SOURCE_PIO) {
                if (!queue_try_add(&g_queue, &data)) {
                    g_pio_drop_count++;
                }
            }
            data = 0;
        }
    }
}

// I2C Initialisation. Using it at 400Khz.
void init_i2c_bus()
{
    i2c_init(I2C_PORT, 400*1000);
    gpio_set_function(I2C_SDA, GPIO_FUNC_I2C);
    gpio_set_function(I2C_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(I2C_SDA);
    gpio_pull_up(I2C_SCL);
}

void init_pio_capture() {
    // Inicializacion de PIO
    PIO pio = pio0;
    g_pio_rx_sm = pio_claim_unused_sm(pio, true);
    // Habilito GPIO como entrada para el PIO
    pio_gpio_init(pio, PIN_TRAMA_IN);
    gpio_pull_down(PIN_TRAMA_IN);
    pio_sm_set_consecutive_pindirs(pio, g_pio_rx_sm, PIN_TRAMA_IN, 1, false);
    // Cargo programa de PIO
    uint32_t offset = pio_add_program(pio, &pwm_capture_program);
    pio_sm_config c = pwm_capture_program_get_default_config(offset);
    // Mapeo PIN_TRAMA_IN tanto para wait pin 0 como para jmp pin
    sm_config_set_in_pins(&c, PIN_TRAMA_IN);
    sm_config_set_jmp_pin(&c, PIN_TRAMA_IN);
    // Unir FIFOs en RX (8 palabras = 64 us de margen)
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    // Divisor de frecuencia para que el PIO corra a PIO_CLK_KHZ
    sm_config_set_clkdiv(&c, frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_SYS) / PIO_CLK_KHZ);
    // Habilito interrupción con máxima prioridad (preempta Wi-Fi/HTTP/USB/PWM)
    pio_set_irq0_source_enabled(pio0, pis_sm0_rx_fifo_not_empty + g_pio_rx_sm, true);
    irq_set_exclusive_handler(PIO0_IRQ_0, pio_irq_handler);
    irq_set_priority(PIO0_IRQ_0, 0);
    irq_set_enabled(PIO0_IRQ_0, true);
    // Habilito el PIO
    pio_sm_init(pio, g_pio_rx_sm, offset, &c);
    pio_sm_set_enabled(pio, g_pio_rx_sm, true);
}


// Handler de la interrupción de final de ciclo (wrap) del PWM
void on_pwm_wrap() {
    uint slice_up = pwm_gpio_to_slice_num(g_pwm_config.pin_up);
    pwm_clear_irq(slice_up);
    set_half_bridge_duty(g_pwm_config, 0);
    pwm_set_irq_enabled(slice_up, false);
    flag_apagar_dacs = true;
}

void process_usb_data() {
    // Recepción de tramas binarias de 16 bits vía USB CDC (MSB-first)
    if (stdio_usb_connected()) {
        int c1 = getchar_timeout_us(0);
        if (c1 != PICO_ERROR_TIMEOUT) {
            int c2 = getchar_timeout_us(2000);
            if (c2 != PICO_ERROR_TIMEOUT) {
                uint16_t rx_trama = ((uint16_t)(c1 & 0xFF) << 8) | (uint16_t)(c2 & 0xFF);
                if (current_source == SOURCE_USB)
                    queue_try_add(&g_queue, &rx_trama);
            }
        }
    }
}

uint8_t parity_check(uint16_t data) {
    uint8_t parity = 0;
    for (int i = 0; i < 15; i++) {
        parity ^= (data >> i) & 1;
    }
    return parity;
}

trama_status_t process_trama(uint16_t trama_data, level_shifter_config_t *level_shifter_config, mcp4725_t dac1, mcp4725_t dac2) {
    // Verificar que la trama tenga el bit de control en 1
    if ((trama_data >> 15) != 1) {
        printf("Error: Trama inválida recibida: 0x%04X\n", trama_data);
        return TRAMA_ERR_CTRL;
    }
    uint8_t parity = (trama_data >> 15) & 0x01;
    if (parity != parity_check(trama_data)) {
        printf("Error: Paridad inválida en la trama: 0x%04X\n", trama_data);
        return TRAMA_ERR_PARITY;
    }
    uint8_t n_estimulo = (trama_data >> 11) & 0x0F;
    uint16_t mag = (trama_data >> 1) & 0x1FF;
    // printf("Trama válida recibida: 0x%04X | Estímulo: %d - %016b | Magnitud: %d\n", trama_data, n_estimulo, 0b11 << (2 * n_estimulo), mag);
    if ((trama_data >> 10) & 0x01) {
        uint16_t dac_val = (uint16_t)((512u - mag) << 3);
        if (dac_val > 4095u) dac_val = 4095u;
        mcp4725_set_raw(dac1, 0, MCP4725_PD_NORMAL);
        mcp4725_set_raw(dac2, dac_val, MCP4725_PD_NORMAL);
    } else {
        mcp4725_set_raw(dac1, mag << 3, MCP4725_PD_NORMAL);
        mcp4725_set_raw(dac2, 0, MCP4725_PD_NORMAL);
    }

    // 2. Seleccion de estímulador
    // Repetir la señal para poder detectarla
    // for (int i = 0; i < 3; i++)
    update_shift_register(level_shifter_config, 0b11 << (2 * n_estimulo));

    // 3. Pulso de disparo del PWM
    uint slice_up = pwm_gpio_to_slice_num(PIN_PWM_UP);
    
    uint32_t irq_status = save_and_disable_interrupts(); // Bloquea IRQs
    set_half_bridge_duty(g_pwm_config, PWM_WRAP / 2);
    pwm_clear_irq(slice_up);             // Limpiar IRQs pendientes
    pwm_set_irq_enabled(slice_up, true);
    restore_interrupts(irq_status);

    // cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, !cyw43_arch_gpio_get(CYW43_WL_GPIO_LED_PIN));
    return TRAMA_OK;
}

int main()
{
    stdio_init_all();

    // Initialise the Wi-Fi chip
    if (cyw43_arch_init()) {
        printf("Wi-Fi init failed\n");
        return -1;
    }
    // GPIO IDLE: pista de 3v3 pasa por el pin
    gpio_init(PIN_PUENTE_3v3);
    gpio_set_dir(PIN_PUENTE_3v3, GPIO_IN);
    gpio_disable_pulls(PIN_PUENTE_3v3);

    // Initialise the input pin for the data frame
    // gpio_init(PIN_TRAMA_IN);
    // gpio_set_dir(PIN_TRAMA_IN, GPIO_IN);
    gpio_pull_down(PIN_TRAMA_IN);

    // Inicialización de cola
    queue_init(&g_queue, sizeof(uint16_t), 16);
    init_pio_capture();

    // Level shifter initialisation
    level_shifter_config_t level_shifter_config = level_shifter_default_config();
    level_shifter_config.pin_sck = PIN_SCK;
    level_shifter_config.pin_mosi = PIN_MOSI;
    level_shifter_config.pin_storage_clk = PIN_STORAGE_CLK;
    level_shifter_config.pin_clear = PIN_CLEAR;
    level_shifter_config.pin_out_en = PIN_OUT_EN;
    init_level_shifter(level_shifter_config);

    // Initialise the I2C bus
    init_i2c_bus();
    mcp4725_t dac1;
    mcp4725_t dac2;
    dac1 = mcp4725_get_default_config();
    dac1.addr = I2C_ADDR_MCP4725_1;
    dac1.i2c = I2C_PORT;
    dac2 = mcp4725_get_default_config();
    dac2.addr = I2C_ADDR_MCP4725_2;
    dac2.i2c = I2C_PORT;

    // Initialise the PWM for the half-bridge
    g_pwm_config = (pwm_complementary_config_t) {
        .pin_up = PIN_PWM_UP,
        .pin_down = PIN_PWM_DOWN,
        .wrap = PWM_WRAP,
        .deadtime_ticks = PWM_DEADTIME_TICKS,
        .pin_pwm_en = PIN_PWM_EN
    };
    init_pwm_deadtime(g_pwm_config);
    set_half_bridge_duty(g_pwm_config, 0);
    irq_set_exclusive_handler(PWM_IRQ_WRAP, on_pwm_wrap);
    irq_set_enabled(PWM_IRQ_WRAP, true);
    
    api_rest_init();
    uint16_t trama_data;
    uint16_t ultima_trama = 0;
    absolute_time_t ultimo_disparo = get_absolute_time();

    // Example to turn on the Pico W LED
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 1);
    
    while (true) {
        // Polling USB condicionado por la API REST
        if (current_source == SOURCE_USB) {
            process_usb_data();
        }
        // Process data from PIO (IRQ)
        if (flag_apagar_dacs) {
            mcp4725_set_raw(dac1, 0, MCP4725_PD_NORMAL);
            mcp4725_set_raw(dac2, 0, MCP4725_PD_NORMAL);
            flag_apagar_dacs = false;
        }

        if(queue_try_remove(&g_queue, &trama_data)) {
            trama_status_t st = process_trama(trama_data, &level_shifter_config, dac1, dac2);
            if (current_source == SOURCE_PIO) {
                api_rest_record_pio_frame(trama_data, st);
            }
            if (st == TRAMA_OK) {
                ultima_trama = trama_data;
                ultimo_disparo = get_absolute_time();
            }
        }
        else if (ultima_trama != 0 && absolute_time_diff_us(ultimo_disparo, get_absolute_time()) > 500) {
            process_trama(ultima_trama, &level_shifter_config, dac1, dac2);
            ultimo_disparo = get_absolute_time();
        }
        sleep_us(50);
    }
}

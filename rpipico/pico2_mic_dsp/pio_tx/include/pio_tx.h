#ifndef _PIO_TX_H_
#define _PIO_TX_H_

#include "pico/stdlib.h"

/**
 * 1 = Envolvente PWM directa (3 / 4.5 / 6 us) para prueba por cable GPIO a GPIO.
 * 0 = Portadora modulada de 2 MHz para enlace RF/bobinas + demodulador de envolvente.
 */
#ifndef PIO_TX_DIRECT_PWM
#define PIO_TX_DIRECT_PWM 1
#endif

/**
 * @brief Inicializa el transmisor por PIO
 * @param gpio numero de GPIO para usar como salida
 */
void pio_tx_init(uint32_t gpio);

/**
 * @brief Devuelve si se termino de enviar el bit por PIO
 * @return true Si termino y esta esperando un nuevo bit
 * @return false Todavia falta terminar la transmision
 */
bool pio_tx_is_done(void);

/**
 * @brief Manda un nuevo bit por PIO
 * @param bit valor del bit a mandar
 */
void pio_tx_start(bool bit);

/**
 * @brief Manda un pulso de sincronismo (CYCLES_NO_BIT, ~4.5 us)
 */
void pio_tx_sync(void);

/**
 * @brief Manda una trama completa de 16 bits precedida por pulso de sincronismo
 * @param trama trama de 16 bits MSB-first
 */
void pio_tx_send_frame(uint16_t trama);

#endif
#include "trama.h"

uint8_t get_parity(uint16_t data) {
    uint8_t parity = 0;
    while (data) {
        parity ^= (data & 1);
        data >>= 1;
    }
    return parity;
}

uint16_t trama_b_generate_signed(uint8_t electrode_number, int16_t amplitude) {
    uint16_t trama =
        (uint16_t)(1u << DATA_MODE_BIT)
        | (uint16_t)((electrode_number & 0x0Fu) << DATA_FILTER_INDEX_BITS)
        | (uint16_t)(((uint16_t)amplitude & 0x3FFu) << DATA_AMPLITUDE_BIT);

    trama |= get_parity(trama & 0xFFFEu); // Paridad par sobre bits 15..1
    return trama;
}

uint16_t trama_b_generate(uint8_t electrode_number, uint16_t amplitude) {
    return trama_b_generate_signed(electrode_number, (int16_t)(amplitude >> 6));
}
/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ZENA_RSE_PKA_H
#define HW_MISC_ZENA_RSE_PKA_H

#define ZENA_RSE_PKA_SRAM_WORDS (0x1800 / 4)
#define ZENA_RSE_PKA_MAX_WORDS 64

typedef struct ZenaRSEPKAState {
    uint32_t regs[0x100 / 4];
    uint32_t sram[ZENA_RSE_PKA_SRAM_WORDS];
    uint32_t write_addr;
    uint32_t read_addr;
} ZenaRSEPKAState;

void zena_rse_pka_reset(ZenaRSEPKAState *s);
uint32_t zena_rse_pka_read(ZenaRSEPKAState *s, unsigned offset);
bool zena_rse_pka_write(ZenaRSEPKAState *s, unsigned offset, uint32_t value);

#endif

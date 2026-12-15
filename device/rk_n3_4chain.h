/* N3 01.00.0900 L1C receive configuration. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_N3_4CHAIN_H
#define RK_N3_4CHAIN_H

#include <stdint.h>

#define N3_RX_BASE  0x712533a8u
#define N3_RX_GROUPS 0x00000202u
#define N3_RXDFE(i) (0x520410b0u + (i) * 0x1000u)
#define N3_GAIN_WORDS 0x71273d4cu

/* The only writable words, indexed from a8. Never include num_groups or the
 * words following the two antenna tables. Keep the trailing 01 in each slot. */
static const uint32_t n3_rx_index[5] = { 0, 2, 3, 10, 11 };
static const uint32_t n3_rx_stock[5] = {
    0x00020200u, 0x01010001u, 0x01000100u, 0x01010001u, 0x01000100u
};
static const uint32_t n3_rx_quad[5] = {
    0x00040400u, 0x00030201u, 0x01030201u, 0x00030201u, 0x01030201u
};

static inline int n3_rx_signature(const uint32_t w[2])
{
    return w[1] == N3_RX_GROUPS && (w[0] == n3_rx_stock[0] || w[0] == n3_rx_quad[0]);
}

static inline int n3_rx_matches(const uint32_t w[14], const uint32_t values[5])
{
    for (unsigned i = 0; i < 5; ++i)
        if (w[n3_rx_index[i]] != values[i]) return 0;
    return 1;
}

/* A null restore image selects enable. Publish count last on enable and
 * first on restore, so L1C never uses four IDs from a two-chain table. */
static inline void n3_rx_batch(uint32_t pairs[5][2], const uint32_t *restore)
{
    for (unsigned i = 0; i < 5; ++i) {
        unsigned j = restore ? i : (i + 1) % 5;
        pairs[i][0] = N3_RX_BASE + 4u * n3_rx_index[j];
        pairs[i][1] = restore ? restore[j] : n3_rx_quad[j];
    }
}

static inline int n3_rx_fallback(uint32_t retries, uint32_t why)
{
    return retries >= 4u && ((why >= 3u && why <= 10u) || retries >= 6u);
}
#endif

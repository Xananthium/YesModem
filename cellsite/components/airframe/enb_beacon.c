/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* See enb_beacon.h. Portable C (built on the PC by host/run.sh too). */

#include "enb_beacon.h"

#include <math.h>

/* 1024-bin grid bin of sync subcarrier k (0..61), matching enb_frame's placement. */
static int sync_bin(int k)
{
	const int off = (int)lroundf(enb_sync_tone_hz(k) / 15000.0f);
	return (off + ENB_FFT) % ENB_FFT;
}

/* What SIB1 advertises: the test PLMN 001-01 unless a card names another (enb_beacon_set_plmn), band 1. */
struct enb_sib1_info enb_beacon_sib1_info = {
	.mcc = 1, .mnc = 1, .mnc_digits = 2, .tac = 1, .cell_id = 0x0001001, .band = 1,
};

void enb_beacon_set_plmn(const uint8_t plmn[3])
{
	enb_beacon_sib1_info.mcc = (plmn[0] & 15) * 100 + (plmn[0] >> 4) * 10 + (plmn[1] & 15);
	/* a two-digit MNC leaves the spare nibble of plmn[1] as 0xF (TS 24.008);
	 * anything else is a three-digit MNC whose third digit sits in that nibble */
	if ((plmn[1] & 0xf0) != 0xf0) {
		enb_beacon_sib1_info.mnc_digits = 3;
		enb_beacon_sib1_info.mnc = (plmn[2] & 15) * 100 + (plmn[2] >> 4) * 10 + (plmn[1] >> 4);
	} else {
		enb_beacon_sib1_info.mnc_digits = 2;
		enb_beacon_sib1_info.mnc = (plmn[2] & 15) * 10 + (plmn[2] >> 4);
	}
}

int enb_beacon_provider(void *vc, int l, float *gr, float *gi)
{
	struct enb_beacon *c = (struct enb_beacon *)vc;
	int placed = 0;

	const int sync = c->sf == 0 || c->sf == 5;   /* PSS/SSS: subframes 0 and 5 only */

	/* CRS, PBCH, the SI message and any more() channels ride this one grid -- the window callback's, which
	 * enb_grid_symbol zeroes at entry (it is the only writer that does, so it goes first): no second scratch,
	 * no copy between two representations of the symbol (the no-PSRAM build needs that 8 KB, 2026-12-26). */
	enb_grid_symbol(&c->mib, c->pci, c->sf, c->sfn, l, gr);   /* CRS; PBCH in subframe 0 */
	if (c->si && enb_dl1a_symbol(c->si, l, gr)) placed = 1;
	if (c->more && c->more(c->more_ctx, l, gr)) placed = 1;

	if (sync && l == 6) {                   /* PSS (added: as the old two-buffer merge, in case of overlap) */
		for (int k = 0; k < 62; k++) {
			float re, im;
			enb_pss_value(c->nid2, k, &re, &im);
			const int b = sync_bin(k);
			gr[2 * b] += re; gr[2 * b + 1] += im;
		}
		placed = 1;
	} else if (sync && l == 5) {             /* SSS */
		int8_t d[62];
		enb_sss_values(c->nid1, c->nid2, c->sfbit, d);
		for (int k = 0; k < 62; k++) {
			const int b = sync_bin(k);
			gr[2 * b] += d[k];
		}
		placed = 1;
	}
	for (int b = 0; b < 2 * ENB_FFT; b++)
		if (gr[b] != 0.0f) { placed = 1; break; }
	return placed;
}

struct enb_beacon enb_beacon_ctx(const struct enb_cell *cell, int which_sf, const struct enb_dl1a *si, float *gf)  /* gf: unused, see the header note */
{
	(void)gf;
	struct enb_beacon ctx = {
		.nid1 = cell->pci / 3, .nid2 = cell->pci % 3, .sfbit = (which_sf == 0) ? 0 : 1,
		.pci = (uint32_t)cell->pci, .sf = which_sf, .sfn = 0,
		.mib = {.nprb = 50, .phich_ext = ENB_PHICH_EXT, .phich_res = ENB_PHICH_RES, .ports = 2},
		.si = si,
	};
	return ctx;
}

/* This cell's SIB2 message. */
static int sib2_message(const struct enb_cell *cell, uint8_t msg[ENB_SIB2_TBS / 8])
{
	struct enb_sib2_info info = ENB_SIB2_INFO_DEFAULT;
	if (cell->ra_preambles) info.ra_preambles = cell->ra_preambles;
	return enb_sib2_message(&info, msg, ENB_SIB2_TBS / 8);
}

int enb_beacon_sib2(struct enb_dl1a *s, const struct enb_cell *cell)
{
	uint8_t msg[ENB_SIB2_TBS / 8];
	if (sib2_message(cell, msg) < 0) return -1;
	return enb_si_prepare(s, (uint32_t)cell->pci, ENB_PHICH_RES, ENB_PHICH_EXT, ENB_SIB2_SF, msg, ENB_SIB2_TBS,
			      ENB_SIB2_ITBS, ENB_SIB2_N1A);
}

int enb_beacon_sib1(struct enb_dl1a *s, const struct enb_cell *cell)
{
	/* systemInfoValueTag: a checksum of SIB2. While the tag stays, a UE keeps the SIB2 it has stored (3 hours). */
	struct enb_sib1_info info = enb_beacon_sib1_info;
	uint8_t msg[ENB_SIB2_TBS / 8];
	if (sib2_message(cell, msg) < 0) return -1;
	for (unsigned i = 0; i < sizeof(msg); i++) info.value_tag = (info.value_tag * 5U + msg[i]) % 32U;
	return enb_sib1_prepare(s, &info, (uint32_t)cell->pci, ENB_PHICH_RES, ENB_PHICH_EXT);
}

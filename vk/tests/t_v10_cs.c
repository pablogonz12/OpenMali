/* SPDX-License-Identifier: MIT. Offline: the arch-10 differences of libkbase's packers (genxml v10.xml vs v11.xml):
 * no SET_STATE_IMM32 (SET_SB_ENTRY instead, op 23, endpoint 3:0 / other 7:4), ZSD bit 21 is not "separated dependency tracking". */
#include <stdio.h>
#include <string.h>
#include "kbase_cs.h"
#include "kbase_draw_v13.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void test_draw_packers(void)
{
	uint32_t d[8];
	const uint64_t va = 0xff123456abcde000ull;
	const uint64_t size = 0x200000123ull;
	const uint32_t res[] = {0xabcde000, 0x01123456, 0x123, 2};
	const uint32_t buf[] = {25, 0x123, 0xabcde000, 0xff123456, 0, 0, 0, 0};
	const uint32_t attr[] = {5u | (1u << 4) | (1u << 8) | (KB_PIXFMT_RGBA8 << 10), 3, 32, 18, 12, 0, 0, 0};
	const uint32_t unused[] = {5u | (KB_PIXFMT_R16F_RGBA << 10), 17, 0, 0, 0, 0, 0, 0};
	memset(d, 0xaa, sizeof d);
	kb_draw_resource(d, va, size, 1);
	CHECK(!memcmp(d, res, sizeof res) && d[4] == 0xaaaaaaaa, "resource size, address and descriptor flag");
	kb_draw_resource(d, va, size, 0);
	CHECK(d[1] == 0x00123456, "resource flag cleared");
	kb_draw_buffer(d, va, (uint32_t)size);
	CHECK(!memcmp(d, buf, sizeof d), "buffer address and padding");
	memset(d, 0xaa, sizeof d);
	kb_draw_attr_1d(d, KB_PIXFMT_RGBA8, 3, 18, 32, 12);
	CHECK(!memcmp(d, attr, sizeof d), "attribute padding");
	memset(d, 0xaa, sizeof d);
	kb_draw_attr_unused(d);
	CHECK(!memcmp(d, unused, sizeof d), "unused attribute padding");
	CHECK(kb_draw_srt_ptr(0x1000, 9) == 0x100c && kb_draw_srt_ptr(0x1000, 8) == 0x1008, "SRT round-up");
	CHECK(kb_draw_fau_ptr(0x2000, 7) == 0x0400000000002000ull, "odd FAU length");
}

static void test_arena_bumps(void)
{
	unsigned char bytes[256];
	memset(bytes, 0xab, sizeof bytes);
	struct kb_arena a = {.bo = {.gpu_va = 0x200000000ull, .cpu = bytes, .size = sizeof bytes}, .off = 65};
	kb_arena_begin(&a);
	uint64_t va = 0;
	CHECK(a.start == 128 && kb_arena_alloc_nz(&a, 80, 64, &va) == bytes + 128 && va == 0x200000080ull,
	      "arena first bump");
	CHECK(kb_arena_alloc_nz(&a, 64, 64, &va) == bytes && a.lapped && a.off == 64 && va == 0x200000000ull,
	      "arena wrap and address");
	CHECK(kb_arena_alloc_nz(&a, 64, 64, NULL) == bytes + 64 && a.off == a.start, "arena exact fill");
	CHECK(!kb_arena_alloc_nz(&a, 1, 1, &va) && a.off == 128 && va == 0x200000000ull, "arena overlap rejected");
	for (unsigned i = 0; i < sizeof bytes; i++)
		CHECK(bytes[i] == 0xab, "non-clearing arena modified byte %u", i);
}

static void test_fau_packers(void)
{
	uint32_t fau[10];
	const uint32_t imm[][2] = {{8, 0x12345678}, {6, 0xabcdef01}, {8, 0xfedcba98}};
	const uint32_t expected[] = {
		0x44000000, 0xc3000000, 0x3f800000, 0x44000000, 0xc3000000, 0x80000000,
		0xabcdef01, 0xaaaaaaaa, 0xfedcba98, 0xaaaaaaaa,
	};
	memset(fau, 0xaa, sizeof fau);
	kb_draw_fau_imm(fau, NULL, 0);
	kb_draw_fau_imm(fau, imm, 3);
	kb_draw_fau_viewport(fau, 1024.0f, -256.0f, 1.0f, -0.0f);
	CHECK(!memcmp(fau, expected, sizeof fau), "FAU viewport, sparse immediates, overwrite order and guards");
}

/* Golden control words independent of both versions of the packers. */
static void test_draw_controls(void)
{
	const struct kb_dcd_opts opts = {.pixel_kill = 7, .zs_update = 6, .allow_fpk_killed = 1, .front_ccw = 1};
	CHECK(kb_draw_dcd0(&opts) == 0x0481002e, "DCD0 mask, update, kill and winding");
	CHECK(kb_draw_dcd0(&(struct kb_dcd_opts){.allow_fpk = 1}) == 0x04800001, "DCD0 forward pixel kill");
	CHECK(kb_draw_dcd1(0x82a5, 0x9801) == 0x000182a5, "DCD1 sample and target masks");
	CHECK(kb_draw_dcd2(0x1abc, 0x2def, 1, 0) == 0x01defabc, "DCD2 stencil, read and write masks");
	CHECK(kb_v13_dcd2(0x1abc, 0x2def, 0, 1, 1, 0) == 0x06defabc, "v13 DCD2 depth and HSR cull");
	CHECK(kb_v13_dcd2(0, 1, 1, 1, 0, 1) == 0x0b001000, "v13 DCD2 HSR culled");
	CHECK(kb_draw_prim_flags_triangles(1) == 0x470008 && kb_draw_prim_flags_triangles(0) == 0x430008,
	      "triangle flags with and without secondary shader");
	CHECK(kb_v13_prim_flags_triangles() == 0x430008, "v13 triangle flags");
	CHECK(kb_draw_scissor(9, 17, 1919, 1079) == 0x0437077f00110009ull, "scissor inclusive maxima");
	CHECK(kb_v13_viewport_hi(9, 17, 1919, 1079) == 0x0437077f00110009ull, "v13 viewport XY");
	CHECK(kb_v13_viewport_lo(1.0f, -0.0f) == 0x800000003f800000ull, "v13 reversed depth with negative zero");
}

int main(void)
{
	test_draw_packers();
	test_draw_controls();
	test_fau_packers();
	test_arena_bumps();
	uint32_t z[KB_ZSD_SIZE / 4];
	uint64_t gate = kb_cs_sync_wait64(68, 70, KB_CS_COND_GREATER);
	CHECK(gate == 0x3500444610000000ull, "SYNC_WAIT64 gate encoding: %llx", (unsigned long long)gate);
	CHECK((gate >> 56) == 53 && ((gate >> 40) & 0xff) == 68 && ((gate >> 32) & 0xff) == 70 &&
	      ((gate >> 28) & 0xf) == 1 && !(gate & 1), "SYNC_WAIT64 opcode/registers/condition/error flag");

	kb_v10 = 0;
	CHECK(kb_cs_set_state_imm32(KB_CS_SB_SEL_ENDPOINT, 3) == 0x1c00000000000003ull + (0ull << 32), "v11 SET_STATE_IMM32 endpoint 3: %llx", (unsigned long long)kb_cs_set_state_imm32(KB_CS_SB_SEL_ENDPOINT, 3));
	kb_draw_zsd_off(z);
	CHECK(z[4] & (1u << 21), "v11 ZSD bit 21 set");

	kb_v10 = 1;
	CHECK(kb_cs_set_state_imm32(KB_CS_SB_SEL_ENDPOINT, 3) == (0x17ull << 56 | 3 | ((uint64_t)KB_CS_SLOT_LS << 4)), "v10 SET_SB_ENTRY endpoint 3: %llx", (unsigned long long)kb_cs_set_state_imm32(KB_CS_SB_SEL_ENDPOINT, 3));
	CHECK(kb_cs_set_state_imm32(KB_CS_SB_SEL_OTHER, 0) == 0, "v10 SB_SEL_OTHER is a NOP");
	CHECK(kb_cs_set_state_imm32(KB_CS_SB_SEL_DEFERRED, 0) == 0, "v10 SB_SEL_DEFERRED is a NOP");
	kb_draw_zsd_off(z);
	CHECK(!(z[4] & (1u << 21)) && (z[4] & (1u << 22)), "v10 ZSD bit 21 clear, bit 22 kept");
	kb_draw_zsd_depth(z, KB_FUNC_ALWAYS, 1);
	CHECK(!(z[4] & (1u << 21)) && (z[4] & (1u << 27)), "v10 ZSD depth write, bit 21 clear");

	printf(fails ? "t_v10_cs: %d FAILED\n" : "t_v10_cs: ok\n", fails);
	return fails != 0;
}

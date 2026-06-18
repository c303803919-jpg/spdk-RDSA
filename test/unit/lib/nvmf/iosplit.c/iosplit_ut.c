/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Intel Corporation. All rights reserved.
 */

#include "spdk/stdinc.h"
#include "spdk_cunit.h"
#include "common/lib/test_env.c"
#include "nvmf/iosplit.c"

static void
test_config_set_get(void)
{
	bool en = true;
	uint32_t cs = 0, th = 0;

	/* Defaults: disabled, 16 KiB / 32 KiB. */
	iosplit_get_config(&en, &cs, &th);
	CU_ASSERT(en == false);
	CU_ASSERT(cs == IOSPLIT_DEFAULT_CHUNK_SIZE);
	CU_ASSERT(th == IOSPLIT_DEFAULT_THRESHOLD);

	/* Set and read back. */
	CU_ASSERT(iosplit_set_config(true, 8192, 16384) == 0);
	iosplit_get_config(&en, &cs, &th);
	CU_ASSERT(en == true);
	CU_ASSERT(cs == 8192);
	CU_ASSERT(th == 16384);

	/* Zero chunk/threshold rejected. */
	CU_ASSERT(iosplit_set_config(true, 0, 16384) == -EINVAL);
	CU_ASSERT(iosplit_set_config(true, 8192, 0) == -EINVAL);

	iosplit_config_cleanup();
	iosplit_get_config(&en, NULL, NULL);
	CU_ASSERT(en == false);
}

static void
test_split_math(void)
{
	uint64_t rel_off, off_bytes;
	uint32_t nb, len;

	/* 10 blocks, 4 per chunk -> 3 children (4,4,2). */
	CU_ASSERT(iosplit_num_children(10, 4) == 3);

	iosplit_child_range(0, 10, 4, 512, &rel_off, &nb, &off_bytes, &len);
	CU_ASSERT(rel_off == 0 && nb == 4 && off_bytes == 0 && len == 2048);

	iosplit_child_range(2, 10, 4, 512, &rel_off, &nb, &off_bytes, &len);
	CU_ASSERT(rel_off == 8 && nb == 2 && off_bytes == 8 * 512 && len == 2 * 512);

	/* Exact multiple: 8 blocks, 4 per chunk -> 2 children. */
	CU_ASSERT(iosplit_num_children(8, 4) == 2);
	/* blocks_per_chunk 0 is clamped to 1. */
	CU_ASSERT(iosplit_num_children(5, 0) == 5);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_set_error_action(CUEA_ABORT);
	CU_initialize_registry();

	suite = CU_add_suite("iosplit", NULL, NULL);
	CU_ADD_TEST(suite, test_config_set_get);
	CU_ADD_TEST(suite, test_split_math);

	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	num_failures = CU_get_number_of_failures();
	CU_cleanup_registry();
	return num_failures;
}

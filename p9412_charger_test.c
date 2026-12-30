// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests of the current limits, included by p9412_charger.c */

#include <kunit/test.h>

static void p9412_test_bpp(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 0, 5000, true), 700000);
	/* A phone that is not in the middle of the pad */
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 0, 4650, true), 700000);
	/* The negotiated power has no meaning here */
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 2, 5000, true), 700000);
}

static void p9412_test_epp(struct kunit *test)
{
	/* 15 W, 5 W and 2.5 W were negotiated, or it is not known */
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 30, 10000, true), 500000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 10, 10000, true), 450000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 5, 10000, true), 225000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 0, 10000, true), 500000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 30, 5000, true), 700000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 30, 12000, true), 416000);
}

static void p9412_test_careful(struct kunit *test)
{
	/* No values to find metal with, or a mode that is not supported */
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 0, 5000, false), 500000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_EPP, 10, 10000, false), 450000);
	KUNIT_EXPECT_EQ(test, p9412_max_current(3, 0, 5000, true), 500000);
	/* The output is off or just coming up */
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 0, 0, true), P9412_START_UA);
	KUNIT_EXPECT_EQ(test, p9412_max_current(P9412_MODE_BPP, 0, 1, true), 700000);
}

static void p9412_test_ramp(struct kunit *test)
{
	int ua = 0, steps = 0;

	KUNIT_EXPECT_EQ(test, p9412_ramp_current(0, 700000), P9412_START_UA);
	KUNIT_EXPECT_EQ(test, p9412_ramp_current(0, 100000), 100000);
	KUNIT_EXPECT_EQ(test, p9412_ramp_current(700000, 450000), 450000);

	while (ua < 700000 && steps++ < 10)
		ua = p9412_ramp_current(ua, 700000);
	KUNIT_EXPECT_EQ(test, ua, 700000);
	KUNIT_EXPECT_EQ(test, steps, 7);
}

static void p9412_test_over_current(struct kunit *test)
{
	int ceiling = 700000, ua, steps, trips;

	KUNIT_EXPECT_EQ(test, p9412_trip_current(525000), 425000);
	KUNIT_EXPECT_EQ(test, p9412_trip_current(225000), P9412_START_UA);
	KUNIT_EXPECT_EQ(test, p9412_trip_current(P9412_START_UA), P9412_START_UA);
	KUNIT_EXPECT_EQ(test, p9412_trip_current(0), P9412_START_UA);

	/* A pad that cannot give 500 mA is found out with the first try */
	for (trips = 0; trips < P9412_MAX_TRIPS; trips++) {
		for (ua = 0, steps = 0; ua < min(ceiling, 500000) && steps < 10; steps++)
			ua = p9412_ramp_current(ua, ceiling);
		if (ua < 500000)
			break;
		ceiling = p9412_trip_current(ua);
	}
	KUNIT_EXPECT_EQ(test, trips, 1);
	KUNIT_EXPECT_EQ(test, ua, 425000);
}

static struct kunit_case p9412_test_cases[] = {
	KUNIT_CASE(p9412_test_bpp),
	KUNIT_CASE(p9412_test_epp),
	KUNIT_CASE(p9412_test_careful),
	KUNIT_CASE(p9412_test_ramp),
	KUNIT_CASE(p9412_test_over_current),
	{ }
};

static struct kunit_suite p9412_test_suite = {
	.name = "p9412_charger",
	.test_cases = p9412_test_cases,
};
kunit_test_suite(p9412_test_suite);

/* pk_aout: a sound port that stops taking grains (a fake one). Copyright CBOC-Vita. MIT licence. */
#include "pk_test.h"
#include "pk_aout.h"
#include "pk_cores.h"

namespace {
struct FakePort {
	int good = 1, opens = 0, releases = 0, outputs = 0, open_fails = 0;
	unsigned long slept = 0, longest = 0;
	int output(int port, const void *) { outputs++; return port == good ? 256 : -1; }
	int open() { opens++; if (open_fails) { open_fails--; return -1; } return ++good; }
	void release(int) { releases++; }
	void sleep_us(unsigned us) { slept += us; if (us > longest) longest = us; }
};
}

TEST(aout_healthy_port_never_waits)
{
	FakePort p;
	int port = 1, failed = 0;
	for (int i = 0; i < 100; i++) CHECK_EQ(pk::aout_write(p, &port, &failed, 0), 0);
	CHECK_EQ(p.outputs, 100);
	CHECK_EQ(p.slept, 0);
	CHECK_EQ(p.opens, 0);
}

TEST(aout_dead_port_waits_then_opens_again)
{
	FakePort p;
	int port = 1, failed = 0, reopened = 0;
	p.good = 7;                         /* port 1 refuses from now on */
	for (int i = 0; i < pk::AOUT_REOPEN_AFTER; i++) {
		const unsigned long before = p.slept;
		reopened += pk::aout_write(p, &port, &failed, 0);
		CHECK(p.slept > before);        /* never a busy loop */
	}
	CHECK_EQ(reopened, 1);
	CHECK_EQ(p.releases, 1);
	CHECK_EQ(port, p.good);
	CHECK_EQ(pk::aout_write(p, &port, &failed, 0), 0);
	CHECK_EQ(failed, 0);
}

TEST(aout_reopen_that_fails_is_tried_again)
{
	FakePort p;
	int port = 1, failed = 0, reopened = 0;
	p.good = 7;
	p.open_fails = 2;
	for (int i = 0; i < pk::AOUT_REOPEN_AFTER + 3; i++) reopened += pk::aout_write(p, &port, &failed, 0);
	CHECK_EQ(reopened, 1);
	CHECK(port >= 0);
	CHECK_EQ(p.releases, 1);
}

TEST(aout_wait_is_shorter_than_the_core_watchdog)
{
	/* the thread beats once per write: on core 3 a longer wait counts as a dead thread and costs the fourth core */
	FakePort p;
	int port = 1, failed = 0;
	p.good = 7;
	p.open_fails = 100;
	for (int i = 0; i < 50; i++) pk::aout_write(p, &port, &failed, 0);
	CHECK(p.longest * 5 / 4 < pk::WatchdogConfig().stall_us);
}

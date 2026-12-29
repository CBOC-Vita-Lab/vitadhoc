/* One grain to the sound port, for the players' audio threads. A port that refuses its grains (seen after a sleep in other software) returns at once:
 * a thread at sound priority that goes straight round again never sleeps (it starves the sound chip thread on its core) and the game stays silent.
 * So a failed write waits, and after a few in a row the port is closed and opened again. Copyright CBOC-Vita. MIT licence. */
#ifndef PK_AOUT_H
#define PK_AOUT_H

namespace pk {

/* AOUT_DEAD_US stays below the core watchdog's 150 ms (pk_cores.h): a longer wait reads as a dead thread and gives up core 3 for the session */
enum { AOUT_REOPEN_AFTER = 10, AOUT_RETRY_US = 10000, AOUT_DEAD_US = 100000 };

/* Sys: int output(int port, const void *buf); int open(); void release(int port); void sleep_us(unsigned us).
 * port < 0 = no port (a reopen that failed): tried again, slowly. Returns 1 when the port was opened again. */
template <class Sys> inline int aout_write(Sys &sys, int *port, int *failed, const void *buf)
{
	if (*port >= 0 && sys.output(*port, buf) >= 0) { *failed = 0; return 0; }
	const bool had = *port >= 0;
	sys.sleep_us(had ? AOUT_RETRY_US : AOUT_DEAD_US);
	if (had && ++*failed < AOUT_REOPEN_AFTER) return 0;
	*failed = 0;
	if (had) sys.release(*port);
	*port = sys.open();
	return *port >= 0 ? 1 : 0;
}

}
#endif

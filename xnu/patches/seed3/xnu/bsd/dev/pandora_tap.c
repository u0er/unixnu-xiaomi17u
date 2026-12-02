/*
 * PANDORA tap script (new file, to be added next to pandora_selftest.c).
 *
 * Why: the island lane can prove everything except the one step that needs a finger on the
 * phone -- tapping Clock, then Timer, then Start, inside a single 240 s session. The kernel
 * already owns the only reliable touch injection entry in this port (`sweet_hid_touch`, used
 * by pandora_selftest.c), so the cheapest fully-automatic route is a small boot-arg script
 * that drives those taps on a timeline and snapshots the screen after each one.
 *
 * Boot arguments (all optional, script runs only when pandora_tap is set):
 *   pandora_tap=SECONDS                 delay before the first tap
 *   pandora_tap_point=X,Y@MS            one tap; repeatable (up to 8), MS relative to start
 *   pandora_tap_thumb=1                 write a sweet_fb_thumb before/after each tap (default 1)
 *
 * Coordinates are in the PRESENTED 1125x2436 display, the same space pandora_selftest uses
 * (`sweet_hid_touch` passes them through untouched). Each "tap" is a down and an up at the same
 * point, 60 ms apart, which is what the panel produces for a quick press.
 *
 * Iteration plan (three boots, each reading the previous thumbnail):
 *   1. `pandora_tap=6 pandora_tap_point=705,1155@2000`      -> opens Clock; thumbnail shows which
 *      tab is on top and where its "Timer" control is;
 *   2. add the Timer tap with the coordinate read from (1);
 *   3. add the Start tap with the coordinate read from (2) -> timer runs -> Live Activity.
 * The lane's bell: after boot 3 the log must show SAUIActivityElement / exec ClockAngel, and the
 * frame must show the timer capsule in the island.
 */
#if defined(PANDORA)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern kern_return_t thread_terminate(thread_t);
extern void sweet_hid_touch(int finger, int down, int x, int y);
extern void sweet_fb_thumb(const char *tag);

#define PANDORA_TAP_MAX 8
#define PANDORA_TAP_MAXLEN 256

static int tp_chan;

static void
tp_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&tp_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

struct tp_point {
	int x;
	int y;
	unsigned at_ms;
};

/* Parses "X,Y@MS" (spaces tolerated) into `out`. Returns 1 on success. */
static int
tp_parse_point(const char *text, struct tp_point *out)
{
	int x = 0, y = 0;
	unsigned at = 0;
	const char *p = text;

	while (*p == ' ') p++;
	if (*p < '0' || *p > '9') return 0;
	while (*p >= '0' && *p <= '9') x = x * 10 + (*p++ - '0');
	if (*p++ != ',') return 0;
	if (*p < '0' || *p > '9') return 0;
	while (*p >= '0' && *p <= '9') y = y * 10 + (*p++ - '0');
	if (*p++ != '@') return 0;
	if (*p < '0' || *p > '9') return 0;
	while (*p >= '0' && *p <= '9') at = at * 10 + (unsigned)(*p++ - '0');
	while (*p == ' ') p++;
	if (*p != '\0') return 0;
	if (x <= 0 || y <= 0 || x >= 1125 || y >= 2436) return 0;
	out->x = x;
	out->y = y;
	out->at_ms = at;
	return 1;
}

/* Splits "A; B; C" into points. Returns the count, or -1 on a parse error. */
static int
tp_parse_script(const char *script, struct tp_point *points, int max)
{
	char buf[PANDORA_TAP_MAXLEN];
	int count = 0;
	char *p;
	int len = 0;

	while (*p && len < (int)sizeof(buf) - 1) {
		buf[len++] = *p++;
	}
	buf[len] = '\0';
	if (*p) return -1;                       /* the script was longer than we can hold */

	p = buf;
	while (*p) {
		char *start = p;
		char saved;
		while (*p && *p != ';') p++;
		saved = *p;
		*p = '\0';
		if (count >= max) return -1;
		if (!tp_parse_point(start, &points[count])) {
			*p = saved;
			return -1;
		}
		*p = saved;
		count++;
		if (*p == ';') p++;
		while (*p == ' ') p++;
	}
	return count;
}

static void
tp_run(void *arg, wait_result_t result)
{
	unsigned start = 0, thumb = 1;
	char script[PANDORA_TAP_MAXLEN];
	struct tp_point points[PANDORA_TAP_MAX];
	int count, i;
	unsigned elapsed = 0;
	(void)arg;
	(void)result;

	if (!PE_parse_boot_argn("pandora_tap", &start, sizeof(start)) || start == 0) {
		return;
	}
	(void)PE_parse_boot_argn("pandora_tap_thumb", &thumb, sizeof(thumb));
	if (!PE_parse_boot_argn("pandora_tap_point", script, sizeof(script))) {
		printf("PANDORA TAP: pandora_tap=%u set but no pandora_tap_point\n", start);
		return;
	}
	count = tp_parse_script(script, points, PANDORA_TAP_MAX);
	if (count <= 0) {
		printf("PANDORA TAP: bad pandora_tap_point \"%s\" (want X,Y@MS; X,Y@MS)\n", script);
		return;
	}
	printf("PANDORA TAP: %d point(s), starting at %u ms\n", count, start * 1000);
	tp_sleep(start * 1000);
	if (thumb) sweet_fb_thumb("tap-start");
	for (i = 0; i < count; i++) {
		unsigned wait = points[i].at_ms > elapsed ? points[i].at_ms - elapsed : 0;
		if (wait) {
			tp_sleep(wait);
			elapsed += wait;
		}
		printf("PANDORA TAP: %d,%d at %u ms\n", points[i].x, points[i].y, points[i].at_ms);
		sweet_hid_touch(0, 1, points[i].x, points[i].y);
		tp_sleep(60);
		sweet_hid_touch(0, 0, points[i].x, points[i].y);
		tp_sleep(40);
		if (thumb) {
			char tag[16];
			tag[0] = 't'; tag[1] = 'a'; tag[2] = 'p';
			tag[3] = (char)('0' + (i % 10));
			tag[4] = '\0';
			sweet_fb_thumb(tag);
		}
	}
	printf("PANDORA TAP: script done\n");
	thread_terminate(current_thread());
}

void
pandora_tap_init(void)
{
	thread_t thread;

	if (kernel_thread_start(tp_run, NULL, &thread) != KERN_SUCCESS) {
		printf("PANDORA TAP: could not start the tap thread\n");
		return;
	}
	thread_deallocate(thread);
}
#endif

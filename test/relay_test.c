/* Host-side unit test for the relay client read path in src/mcast.c:
 * the bounded wait, peer-close detection, the dead-source cutoff and
 * the dead-client reaper - the "zombie slots" fix (a client that hung
 * up while its group was silent used to hold its slot until the daemon
 * restarted; twenty of those and every zap got 503).
 *
 * Includes mcast.c directly and drives a hand-built group/client pair
 * with the real client ring and a socketpair standing in for the HTTP
 * client socket.
 *
 *   gcc -std=gnu99 -Wall -Wextra -Isrc -o /tmp/relay_test \
 *       test/relay_test.c src/log.c src/util.c src/fcc.c -lpthread
 *   /tmp/relay_test
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>

#include "mcast.c"

static struct mgroup G;
static struct mcast_client C, C2;
static unsigned char ring[1 << 16];
static int sv[2];
static int fails;

static int64_t elapsed_ms(int64_t t0)
{
	return util_now_ms() - t0;
}

static void check(const char *name, int ok)
{
	printf("%-38s %s\n", name, ok ? "PASS" : "FAIL");
	if (!ok)
		fails++;
}

static void client_init(struct mcast_client *c, unsigned char *buf)
{
	memset(c, 0, sizeof(*c));
	pthread_mutex_init(&c->mu, NULL);
	cv_init_monotonic(&c->cv);
	c->buf = buf;
	c->cap = 4096;
	c->fd = -1;
	c->g = &G;
}

static void setup(void)
{
	memset(&G, 0, sizeof(G));
	pthread_mutex_init(&G.lock, NULL);
	G.last_data_s = (int)(util_now_ms() / 1000);   /* source alive */
	client_init(&C, ring);
	G.clients = &C;
}

/* the HTTP client socket: sv[0] is iptvd's side, sv[1] the peer */
static void peer_open(void)
{
	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	C.fd = sv[0];
}

static void push(const char *s)
{
	group_push(&G, (const unsigned char *)s, (int)strlen(s));
}

static void *push_soon(void *unused)
{
	(void)unused;
	usleep(150000);
	push("abc");
	return NULL;
}

static void *halt_soon(void *unused)
{
	(void)unused;
	usleep(100000);
	mcast_relay_halt(&C);
	return NULL;
}

static void *release_soon(void *unused)
{
	(void)unused;
	usleep(200000);
	S.nclients--;            /* the owner's mcast_relay_close */
	return NULL;
}

int main(void)
{
	unsigned char buf[64];
	pthread_t th;
	int64_t t0;
	int n;

	/* 1. a silent group does not park the caller: one bounded slice */
	setup();
	t0 = util_now_ms();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("silent slice returns 0", n == 0);
	check("silent slice lasts ~RELAY_WAIT_MS",
	      elapsed_ms(t0) >= RELAY_WAIT_MS - 100 &&
	      elapsed_ms(t0) < RELAY_WAIT_MS + 900);

	/* 2. the peer is still there: nothing yet, client stays alive */
	setup(); peer_open();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("peer alive keeps the client", n == 0 && !C.dead);
	close(sv[0]); close(sv[1]);

	/* 3. the peer hung up while the group was silent */
	setup(); peer_open(); close(sv[1]);
	t0 = util_now_ms();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("peer closed ends the client", n == -1 && C.dead == 1);
	check("peer close noticed within a slice",
	      elapsed_ms(t0) < RELAY_WAIT_MS + 900);
	close(sv[0]);

	/* 3b. no socket attached (fd < 0) is never misread as closed */
	setup();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("no socket never looks closed", n == 0 && !C.dead);

	/* 4. the source went dead */
	setup();
	G.last_data_s -= RELAY_IDLE_S + 1;
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("dead source ends the client", n == -1 && C.dead == 1);

	/* 5. data arriving mid-slice wakes the reader */
	setup();
	pthread_create(&th, NULL, push_soon, NULL);
	t0 = util_now_ms();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	pthread_join(th, NULL);
	check("data wakes the slice",
	      n == 3 && memcmp(buf, "abc", 3) == 0 &&
	      elapsed_ms(t0) < RELAY_WAIT_MS - 100);

	/* 6. queued data is returned at once, in order */
	setup(); push("0123456789");
	n = mcast_relay_read(&C, buf, 4);
	n += mcast_relay_read(&C, buf + 4, sizeof(buf) - 4);
	check("ring data drains in order",
	      n == 10 && memcmp(buf, "0123456789", 10) == 0);

	/* 7. xcode_close's halt unblocks a waiting read */
	setup();
	pthread_create(&th, NULL, halt_soon, NULL);
	t0 = util_now_ms();
	n = mcast_relay_read(&C, buf, sizeof(buf));
	pthread_join(th, NULL);
	check("halt unblocks the read",
	      n == -1 && elapsed_ms(t0) < RELAY_WAIT_MS - 100);

	/* 8. table full: the reaper marks only the departed client, and a
	 * table that stays full is reported as such */
	setup();
	client_init(&C2, ring + 8192);
	C.next = &C2;
	int live[2], gone[2];
	socketpair(AF_UNIX, SOCK_STREAM, 0, live);
	socketpair(AF_UNIX, SOCK_STREAM, 0, gone);
	C2.fd = live[0];
	C.fd = gone[0];
	close(gone[1]);
	S.groups = &G; S.ngroups = 1; S.nclients = 2;
	t0 = util_now_ms();
	check("reaper reports a still-full table", mcast_reap_dead(1) == 0);
	check("reaper waits no longer than REAP_WAIT_MS",
	      elapsed_ms(t0) < REAP_WAIT_MS + 900);
	check("reaper marked the departed client", C.dead == 1);
	check("reaper left the live client", C2.dead == 0);
	n = mcast_relay_read(&C, buf, sizeof(buf));
	check("marked client's read ends", n == -1);
	close(live[0]); close(live[1]); close(gone[0]);

	/* 9. a slot released while the reaper waits turns into a go
	 * (max_clients 2, both taken, one owner closing) */
	setup(); peer_open(); close(sv[1]);
	S.groups = &G; S.ngroups = 1; S.nclients = 2;
	pthread_create(&th, NULL, release_soon, NULL);
	t0 = util_now_ms();
	n = mcast_reap_dead(2);
	pthread_join(th, NULL);
	check("reaper waits for a released slot",
	      n == 1 && elapsed_ms(t0) < REAP_WAIT_MS - 100);
	close(sv[0]);
	S.groups = NULL; S.ngroups = S.nclients = 0;

	/* 10. nothing to reap: no wait, nobody touched */
	setup(); peer_open();
	S.groups = &G; S.ngroups = 1; S.nclients = 1;
	t0 = util_now_ms();
	n = mcast_reap_dead(1);
	check("nothing to reap returns at once",
	      n == 0 && elapsed_ms(t0) < 500 && !C.dead);
	close(sv[0]); close(sv[1]);
	S.groups = NULL; S.ngroups = S.nclients = 0;

	printf("%s (%d failure(s))\n", fails ? "TESTS FAILED" : "all tests passed", fails);
	return fails ? 1 : 0;
}

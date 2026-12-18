/*
 * Does a refused conditional update damage an unrelated, acknowledged write?
 *
 * Some threads repeat a conditional insert of a large value on an akey that already exists in
 * object X: every call must fail with -DER_EXIST and change nothing. Other threads write plain
 * large values to new akeys of object Y (another object). Every 4 KiB block of every value names
 * its writer and its call, and the rest of the block is a pattern that follows from that. After the
 * run all acknowledged values of Y are read once and compared. A block that holds another call's
 * data is reported with the call whose data it is.
 *
 * Build: gcc -O2 -o repro repro.c -ldaos -ldaos_common -lgurt -luuid -lpthread
 * Run:   ./repro <pool> [--oclass SX] [--refused-size 16384] [--victim-size 16384] [--refusers 4]
 * [--victims 4]
 *                [--seconds 20]
 * Exit:  0 no damaged value, 1 at least one damaged value, 2 setup or workload error.
 * Creates and destroys the container "repro-refused-<pid>".
 */
#include <daos.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BLOCK      4096
#define HDR        24 /* magic, thread, counter, block, total size */
#define DKEYS      64 /* enough dkeys to reach every target of a striped object */
#define MAX_THR    64
#define MAX_REPORT 5
#define SEED_LEN   64
#define MAGIC_REF  0x46464552u /* a refused call's value */
#define MAGIC_VIC  0x43495652u /* a victim's value */

struct opts {
	const char *pool, *oclass;
	unsigned    refused_size, victim_size, refusers, victims, seconds;
};
struct thr {
	daos_handle_t      oh;
	int                id, role; /* role 0: refuser, 1: victim */
	double             deadline;
	const struct opts *o;
	uint64_t           calls, refused,
	    other; /* refuser: calls, -DER_EXIST, anything else (0 would be a failure to refuse) */
	uint64_t *acked, nacked, cap; /* victim: the counters of the acknowledged writes */
	uint64_t  failed;             /* victim: writes that returned an error */
	int       error;              /* out of memory */
};

/* Prints which call failed and with which code; returns the code. */
static int
check(int rc, const char *what)
{
	if (rc)
		fprintf(stderr, "%s failed: %d (%s)\n", what, rc, d_errstr(rc));
	return rc;
}

static double
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
put32(uint8_t *b, uint32_t v)
{
	memcpy(b, &v, 4);
}
static void
put64(uint8_t *b, uint64_t v)
{
	memcpy(b, &v, 8);
}
static uint8_t
pattern(int role, unsigned thread, uint64_t counter, unsigned block, size_t i)
{
	return (uint8_t)(counter * 31u + i * (2u * thread + 1u) + role * 7u + block * 13u);
}

/* One 4 KiB block (the last may be shorter) of the value of (role, thread, counter). */
static void
make_block(uint8_t *b, size_t n, int role, unsigned thread, uint64_t counter, unsigned block,
	   size_t total)
{
	size_t i;

	for (i = 0; i < n; i++)
		b[i] = pattern(role, thread, counter, block, i);
	put32(b, role ? MAGIC_VIC : MAGIC_REF);
	put32(b + 4, thread);
	put64(b + 8, counter);
	put32(b + 16, block);
	put32(b + 20, (uint32_t)total);
}

static void
make_value(uint8_t *v, size_t len, int role, unsigned thread, uint64_t counter)
{
	size_t off;

	for (off = 0; off < len; off += BLOCK)
		make_block(v + off, len - off < BLOCK ? len - off : BLOCK, role, thread, counter,
			   off / BLOCK, len);
}

static int
update(daos_handle_t oh, const char *dkey, const char *akey, const void *v, size_t len,
       int conditional)
{
	d_iov_t     dk, iov;
	d_sg_list_t sgl = {.sg_nr = 1, .sg_iovs = &iov};
	daos_iod_t  iod = {.iod_type  = DAOS_IOD_SINGLE,
			   .iod_size  = len,
			   .iod_nr    = 1,
			   .iod_flags = conditional ? DAOS_COND_AKEY_INSERT : 0};

	d_iov_set(&dk, (void *)dkey, strlen(dkey));
	d_iov_set(&iod.iod_name, (void *)akey, strlen(akey));
	d_iov_set(&iov, (void *)v, len);
	return daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_PER_AKEY, &dk, 1, &iod, &sgl, NULL);
}

static int
fetch(daos_handle_t oh, const char *dkey, const char *akey, void *buf, size_t cap, size_t *len)
{
	d_iov_t     dk, iov;
	d_sg_list_t sgl = {.sg_nr = 1, .sg_iovs = &iov};
	daos_iod_t  iod = {.iod_type = DAOS_IOD_SINGLE, .iod_size = DAOS_REC_ANY, .iod_nr = 1};
	int         rc;

	d_iov_set(&dk, (void *)dkey, strlen(dkey));
	d_iov_set(&iod.iod_name, (void *)akey, strlen(akey));
	d_iov_set(&iov, buf, cap);
	rc   = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dk, 1, &iod, &sgl, NULL, NULL);
	*len = rc ? 0 : iod.iod_size;
	return rc;
}

static void *
worker(void *arg)
{
	struct thr *t   = arg;
	size_t      len = t->role ? t->o->victim_size : t->o->refused_size;
	uint8_t    *buf = malloc(len);
	uint64_t    c;

	if (!buf) {
		t->error = 1;
		return NULL;
	}
	for (c = 0; now() < t->deadline && !t->error; c++) {
		char dk[32], ak[48];
		int  rc;

		make_value(buf, len, t->role, t->id, c);
		if (!t->role) {
			snprintf(dk, sizeof(dk), "x%u", (unsigned)((c + t->id * 7u) % DKEYS));
			rc = update(t->oh, dk, "k", buf, len,
				    1); /* the akey exists: must be refused */
			t->calls++;
			t->refused += rc == -DER_EXIST;
			t->other += rc != -DER_EXIST;
		} else {
			snprintf(dk, sizeof(dk), "y%u",
				 (unsigned)((c * t->o->victims + t->id) % DKEYS));
			snprintf(ak, sizeof(ak), "w.%d.%" PRIu64, t->id, c);
			rc = update(t->oh, dk, ak, buf, len, 0);
			if (rc == 0) {
				if (t->nacked == t->cap) {
					uint64_t *grown =
					    realloc(t->acked, (t->cap ? 2 * t->cap : 1024) *
								  sizeof(*t->acked));

					if (!grown) {
						t->error = 1;
						break;
					}
					t->acked = grown;
					t->cap   = t->cap ? 2 * t->cap : 1024;
				}
				t->acked[t->nacked++] = c;
			} else {
				t->failed++;
			}
		}
	}
	free(buf);
	return NULL;
}

/* Read the acknowledged values of Y once; report the damaged ones. Returns their number. */
static unsigned
verify(daos_handle_t yoh, struct thr *th, unsigned n, const struct opts *o, int *error)
{
	size_t   cap = o->victim_size + BLOCK, len, off, i;
	uint8_t *buf = malloc(cap), *want = malloc(BLOCK);
	unsigned i_t, damaged = 0, reported = 0;
	uint64_t k;

	if (!buf || !want) {
		*error = 1;
		return 0;
	}
	for (i_t = 0; i_t < n; i_t++) {
		if (!th[i_t].role)
			continue;
		for (k = 0; k < th[i_t].nacked; k++) {
			uint64_t c = th[i_t].acked[k];
			char     dk[32], ak[48];
			int      rc, bad = 0;

			snprintf(dk, sizeof(dk), "y%u",
				 (unsigned)((c * o->victims + th[i_t].id) % DKEYS));
			snprintf(ak, sizeof(ak), "w.%d.%" PRIu64, th[i_t].id, c);
			rc = fetch(yoh, dk, ak, buf, cap, &len);
			if (rc || len != o->victim_size) {
				printf("value %s/%s: read returned %d, %zu bytes (expected %u)\n",
				       dk, ak, rc, len, o->victim_size);
				damaged++;
				continue;
			}
			for (off = 0; off < len; off += BLOCK) {
				size_t n_ = len - off < BLOCK ? len - off : BLOCK;

				make_block(want, n_, 1, th[i_t].id, c, off / BLOCK, len);
				if (memcmp(buf + off, want, n_) == 0)
					continue;
				if (!bad++ && reported++ < MAX_REPORT) {
					uint32_t magic = *(uint32_t *)(buf + off),
						 rt    = *(uint32_t *)(buf + off + 4);
					uint64_t rcnt  = *(uint64_t *)(buf + off + 8);
					size_t   same  = 0;

					if (magic == MAGIC_REF) { /* how much of this block is that
								     refused call's data */
						make_block(want, n_, 0, rt, rcnt,
							   *(uint32_t *)(buf + off + 16),
							   *(uint32_t *)(buf + off + 20));
						for (i = 0; i < n_; i++)
							same += buf[off + i] == want[i];
					}
					printf(
					    "damaged value %s/%s (victim thread %d, write %" PRIu64
					    "): block %zu holds %s"
					    " (refuser thread %u, call %" PRIu64
					    "), %zu of %zu bytes match it\n",
					    dk, ak, th[i_t].id, c, off / BLOCK,
					    magic == MAGIC_REF ? "data of the refused call"
							       : "other data",
					    rt, rcnt, same, n_);
				}
			}
			damaged += bad != 0;
		}
	}
	free(buf);
	free(want);
	return damaged;
}

int
main(int argc, char **argv)
{
	struct opts   o = {NULL, "SX", 16384, 16384, 4, 4, 20};
	daos_handle_t poh, coh, xoh, yoh;
	daos_obj_id_t xid = {0}, yid = {0};
	daos_prop_t  *prop = daos_prop_alloc(1);
	struct thr    th[2 * MAX_THR];
	pthread_t     tid[2 * MAX_THR];
	char          label[64], dk[32];
	uint8_t       seed[SEED_LEN];
	uint64_t      lo, calls = 0, refused = 0, other = 0, acked = 0, failed = 0;
	unsigned      i, n = 0, damaged;
	double        t_end;
	int           rc = 2, err = 0;
	memset(th, 0, sizeof(th));
	for (i = 1; i < (unsigned)argc; i++) {
		char *a = argv[i];
		char *v = i + 1 < (unsigned)argc ? argv[i + 1] : "";
		if (!strcmp(a, "--oclass")) {
			o.oclass = v;
			i++;
		} else if (!strcmp(a, "--refused-size")) {
			o.refused_size = atoi(v);
			i++;
		} else if (!strcmp(a, "--victim-size")) {
			o.victim_size = atoi(v);
			i++;
		} else if (!strcmp(a, "--refusers")) {
			o.refusers = atoi(v);
			i++;
		} else if (!strcmp(a, "--victims")) {
			o.victims = atoi(v);
			i++;
		} else if (!strcmp(a, "--seconds")) {
			o.seconds = atoi(v);
			i++;
		} else if (a[0] != '-' && !o.pool)
			o.pool = a;
		else
			o.pool = NULL;
	}
	if (!o.pool || o.refused_size < HDR || o.victim_size < HDR || o.refusers > MAX_THR ||
	    o.victims < 1 || o.victims > MAX_THR || !prop) {
		fprintf(stderr,
			"usage: %s <pool> [--oclass C] [--refused-size B] [--victim-size B] "
			"[--refusers N] [--victims N] "
			"[--seconds S]\n",
			argv[0]);
		return 2;
	}
	prop->dpp_entries[0].dpe_type =
	    DAOS_PROP_CO_REDUN_FAC; /* no replication: a pool with rd_fac 1 needs this for S1/SX */
	prop->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RF0;
	snprintf(label, sizeof(label), "repro-refused-%d", (int)getpid());
	if (check(daos_init(), "daos_init") ||
	    check(daos_pool_connect(o.pool, NULL, DAOS_PC_RW, &poh, NULL, NULL),
		  "daos_pool_connect"))
		return 2;
	if (check(daos_cont_create_with_label(poh, label, prop, NULL, NULL),
		  "daos_cont_create_with_label") ||
	    check(daos_cont_open(poh, label, DAOS_COO_RW, &coh, NULL, NULL), "daos_cont_open") ||
	    check(daos_cont_alloc_oids(coh, 2, &lo, NULL), "daos_cont_alloc_oids"))
		return 2;
	xid.lo = lo;
	yid.lo = lo + 1;

	if (check(daos_obj_generate_oid(coh, &xid, DAOS_OT_MULTI_HASHED,
					daos_oclass_name2id(o.oclass), 0, 0),
		  "daos_obj_generate_oid (X)") ||
	    check(daos_obj_generate_oid(coh, &yid, DAOS_OT_MULTI_HASHED,
					daos_oclass_name2id(o.oclass), 0, 0),
		  "daos_obj_generate_oid (Y)") ||
	    check(daos_obj_open(coh, xid, DAOS_OO_RW, &xoh, NULL), "daos_obj_open (X)") ||
	    check(daos_obj_open(coh, yid, DAOS_OO_RW, &yoh, NULL), "daos_obj_open (Y)"))
		return 2;
	memset(seed, 0x5a, sizeof(seed));
	for (i = 0; i < DKEYS; i++) { /* the akey every refuser aims at, on every dkey of X */
		snprintf(dk, sizeof(dk), "x%u", i);
		if (check(update(xoh, dk, "k", seed, sizeof(seed), 0),
			  "daos_obj_update (seeding object X)"))
			return 2;
	}
	t_end = now() + o.seconds;
	for (i = 0; i < o.refusers + o.victims; i++, n++) {
		th[n].role     = i >= o.refusers;
		th[n].id       = th[n].role ? i - o.refusers : i;
		th[n].oh       = th[n].role ? yoh : xoh;
		th[n].deadline = t_end;
		th[n].o        = &o;
		if (pthread_create(&tid[n], NULL, worker, &th[n])) {
			fprintf(stderr, "pthread_create failed\n");
			return 2;
		}
	}
	for (i = 0; i < n; i++)
		pthread_join(tid[i], NULL);
	for (i = 0; i < n; i++) {
		calls += th[i].calls;
		refused += th[i].refused;
		other += th[i].other;
		acked += th[i].nacked;
		failed += th[i].failed;
		err |= th[i].error;
		if ((th[i].role && !th[i].nacked) || (!th[i].role && !th[i].calls)) {
			fprintf(stderr, "thread %u did not complete any %s calls\n", i,
				th[i].role ? "successful write" : "conditional");
			err = 1;
		}
	}
	damaged = verify(yoh, th, n, &o, &err);
	printf("refused-size=%u victim-size=%u class=%s seconds=%u refusers=%u victims=%u\n",
	       o.refused_size, o.victim_size, o.oclass, o.seconds, o.refusers, o.victims);
	printf("conditional calls=%" PRIu64 " refused=%" PRIu64 " not-refused=%" PRIu64
	       "  acknowledged writes=%" PRIu64 " damaged values=%u  failed victim writes=%" PRIu64
	       "\n",
	       calls, refused, other, acked, damaged, failed);
	if (err || other || failed) {
		fprintf(stderr, "workload or verification failed\n");
		rc = 2;
	} else {
		rc = damaged ? 1 : 0;
	}
	daos_obj_close(xoh, NULL);
	daos_obj_close(yoh, NULL);

	daos_cont_close(coh, NULL);
	daos_cont_destroy(poh, label, 1, NULL);
	daos_pool_disconnect(poh, NULL);
	daos_fini();
	return rc;
}

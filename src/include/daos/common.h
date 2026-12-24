/**
 * (C) Copyright 2015-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef __DAOS_COMMON_H__
#define __DAOS_COMMON_H__

#include <sys/time.h>
#include <sys/types.h>
#include <sys/param.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <assert.h>
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <byteswap.h>

#include <daos_errno.h>
#include <daos/debug.h>
#include <gurt/hash.h>
#include <gurt/common.h>
#include <cart/api.h>
#include <daos_types.h>
#include <daos_obj.h>
#include <daos_prop.h>
#include <daos_security.h>
#include <daos/profile.h>
#include <daos/dtx.h>
#include <daos/cmd_parser.h>

#define DAOS_ON_VALGRIND D_ON_VALGRIND

#define DF_OID		DF_U64"."DF_U64
#define DP_OID(o)	(o).hi, (o).lo

#define DF_UOID		DF_OID".%u.%u"
#define DP_UOID(uo)	DP_OID((uo).id_pub), (uo).id_shard, (uo).id_layout_ver
#define DF_BOOL "%s"
#define DP_BOOL(b) ((b) ? "true" : "false")
#define DF_IOV "<%p, %zu/%zu>"
#define DP_IOV(i) (i)->iov_buf, (i)->iov_len, (i)->iov_buf_len
#define MAX_TREE_ORDER_INC	7

struct daos_node_overhead {
	/** Node size in bytes for tree with only */
	int	no_size;
	/** Order of node */
	int	no_order;
};

/** Overheads for a tree */
struct daos_tree_overhead {
	/** Overhead for full size of leaf tree node */
	struct daos_node_overhead	to_leaf_overhead;
	/** Overhead for full size intermediate tree node */
	int				to_int_node_size;
	/** Overhead for dynamic tree nodes */
	struct daos_node_overhead	to_dyn_overhead[MAX_TREE_ORDER_INC];
	/** Number of dynamic tree node sizes */
	int                             to_dyn_count;
	/** Inline metadata size for each record */
	int                             to_node_rec_msize;
	/** Dynamic metadata size of an allocated record. */
	int                             to_record_msize;
};

/** Points to a byte in an iov, in an sgl */
struct daos_sgl_idx {
	uint32_t	iov_idx; /** index of iov */
	daos_off_t	iov_offset; /** byte offset of iov buf */
};

#define DF_SGL_IDX "{idx: %d, offset: "DF_U64"}"
#define DP_SGL_IDX(i) (i)->iov_idx, (i)->iov_offset

/*
 * add bytes to the sgl index offset. If the new offset is greater than or
 * equal to the indexed iov len, move the index to the next iov in the sgl.
 */
static inline void
sgl_move_forward(d_sg_list_t *sgl, struct daos_sgl_idx *sgl_idx, uint64_t bytes)
{
	sgl_idx->iov_offset += bytes;
	D_DEBUG(DB_TRACE, "Moving sgl index forward by %lu bytes."
			  "Idx: "DF_SGL_IDX"\n",
		bytes, DP_SGL_IDX(sgl_idx));

	/** move to next iov if necessary */
	if (sgl_idx->iov_offset >= sgl->sg_iovs[sgl_idx->iov_idx].iov_buf_len) {
		sgl_idx->iov_idx++;
		sgl_idx->iov_offset = 0;
		D_DEBUG(DB_TRACE, "Moving to next iov in sgl\n");
	}
	D_DEBUG(DB_TRACE, "Idx: "DF_SGL_IDX"\n", DP_SGL_IDX(sgl_idx));
}

static inline void *
sgl_indexed_byte(d_sg_list_t *sgl, struct daos_sgl_idx *sgl_idx)
{
	D_DEBUG(DB_TRACE, "Idx: "DF_SGL_IDX"\n", DP_SGL_IDX(sgl_idx));
	if (sgl_idx->iov_idx > sgl->sg_nr_out - 1) {
		D_DEBUG(DB_TRACE, "Index too high. Returning NULL\n");
		return NULL;
	}
	return sgl->sg_iovs[sgl_idx->iov_idx].iov_buf + sgl_idx->iov_offset;
}

/*
 * If the byte count will exceed the current indexed iov, then move to
 * the next.
 */
static inline void
sgl_test_forward(d_sg_list_t *sgl, struct daos_sgl_idx *sgl_idx, uint64_t bytes)
{
	D_DEBUG(DB_TRACE, "Before Idx: "DF_SGL_IDX"\n", DP_SGL_IDX(sgl_idx));
	if (sgl_idx->iov_offset + bytes >
	    sgl->sg_iovs[sgl_idx->iov_idx].iov_len) {
		sgl_idx->iov_idx++;
		sgl_idx->iov_offset = 0;
	}
	D_DEBUG(DB_TRACE, "After Idx: "DF_SGL_IDX"\n", DP_SGL_IDX(sgl_idx));
}

/*
 * Each thread has DF_UUID_MAX number of thread-local buffers for UUID strings.
 * Each debug message can have at most this many DP_UUIDs.
 *
 * DF_UUID prints the first eight characters of the string representation,
 * while DF_UUIDF prints the full 36-character string representation. DP_UUID()
 * matches both DF_UUID and DF_UUIDF.
 */
#define DF_UUID_MAX	8
#define DF_UUID		"%.8s"
#define DF_UUIDF	"%s"
char *DP_UUID(const void *uuid);

/* For prefixes of error messages about a container */
#define DF_CONT			DF_UUID"/"DF_UUID
#define DP_CONT(puuid, cuuid)	DP_UUID(puuid), DP_UUID(cuuid)
#define DF_CONTF		DF_UUIDF"/"DF_UUIDF

#ifdef DAOS_BUILD_RELEASE

#define DF_KEY       "[%d]"
#define DP_KEY(_key) (int)((_key)->iov_len)

#define DF_DE        "de[%zi]"
#define DP_DE(_de)   strnlen(_de, NAME_MAX)

#define DF_PATH        "path[%zi]"
#define DP_PATH(_path) strnlen((_path), PATH_MAX)

#else

char *
daos_key2str(daos_key_t *key);

#define DF_KEY      "[%d] '%s'"
#define DP_KEY(key) (int)(key)->iov_len, daos_key2str(key)

char *
daos_de2str(const char *de);

#define DF_DE       "de'%s'"
#define DP_DE(_de)  daos_de2str(_de)

char *
daos_path2str(const char *path);

#define DF_PATH        "path'%s'"
#define DP_PATH(_path) daos_path2str(_path)

#endif

#define DF_RECX			"["DF_X64"-"DF_X64"]"
#define DP_RECX(r)		(r).rx_idx, ((r).rx_idx + (r).rx_nr - 1)
#define DF_IOM			"{nr: %d, lo: "DF_RECX", hi: "DF_RECX"}"
#define DP_IOM(m)		(m)->iom_nr, DP_RECX((m)->iom_recx_lo), \
				DP_RECX((m)->iom_recx_hi)

static inline uint64_t
daos_u64_hash(uint64_t val, unsigned int bits)
{
	uint64_t hash = val;

	hash *= DGOLDEN_RATIO_PRIME_64;
	return hash >> (64 - bits);
}

static inline uint32_t
daos_u32_hash(uint64_t key, unsigned int bits)
{
	return (DGOLDEN_RATIO_PRIME_32 * key) >> (32 - bits);
}

#define LOWEST_BIT_SET(x)       ((x) & ~((x) - 1))

static inline uint8_t
isset_range(uint8_t *bitmap, uint32_t start, uint32_t end)
{
	uint32_t index;

	for (index = start; index <= end; ++index)
		if (isclr(bitmap, index))
			return 0;

	return 1;
}

static inline uint8_t
isclr_range(uint8_t *bitmap, uint32_t start, uint32_t end)
{
	uint32_t index;

	for (index = start; index <= end; ++index)
		if (isset(bitmap, index))
			return 0;

	return 1;
}

static inline void
clrbit_range(uint8_t *bitmap, uint32_t start, uint32_t end)
{
	uint32_t index;

	for (index = start; index <= end; ++index)
		clrbit(bitmap, index);
}

static inline void
setbit_range(uint8_t *bitmap, uint32_t start, uint32_t end)
{
	uint32_t index;

	for (index = start; index <= end; ++index)
		setbit(bitmap, index);
}

static inline void
setbits64(uint64_t *bmap, int at, int bits)
{
	setbit_range((uint8_t *)bmap, at, at + bits - 1);
}

static inline void
clrbits64(uint64_t *bmap, int at, int bits)
{
	clrbit_range((uint8_t *)bmap, at, at + bits - 1);
}

#define setbit64(bm, at)	setbit(((uint8_t *)bm), at)
#define clrbit64(bm, at)	clrbit(((uint8_t *)bm), at)
#define isset64(bm, at)		isset(((uint8_t *)bm), at)

int
daos_find_bits(uint64_t *used, uint64_t *reserved, int bmap_sz, int bits_min, int *bits);
int
daos_count_free_bits(uint64_t *used, int bmap_sz);

static inline unsigned int
daos_power2_nbits(unsigned int val)
{
	unsigned int shift;

	for (shift = 1; (val >> shift) != 0; shift++);

	return val == LOWEST_BIT_SET(val) ? shift - 1 : shift;
}

static inline bool
daos_uuid_valid(const uuid_t uuid)
{
	return uuid && !uuid_is_null(uuid);
}

static inline bool
daos_rank_list_valid(const d_rank_list_t *rl)
{
	return rl && rl->rl_ranks && rl->rl_nr;
}

static inline uint64_t
daos_get_ntime(void)
{
	struct timespec	tv;

	d_gettime(&tv);
	return ((uint64_t)tv.tv_sec * NSEC_PER_SEC + tv.tv_nsec);
}

static inline uint64_t
daos_getntime_coarse(void)
{
	struct timespec	tv;

	clock_gettime(CLOCK_MONOTONIC_COARSE, &tv);
	return ((uint64_t)tv.tv_sec * NSEC_PER_SEC + tv.tv_nsec);
}

static inline uint64_t
daos_wallclock_secs(void)
{
	struct timespec         now;
	int                     rc;

	rc = clock_gettime(CLOCK_REALTIME, &now);
	if (rc) {
		D_ERROR("clock_gettime failed, rc: %d, errno %d(%s).\n",
			rc, errno, strerror(errno));
		return 0;
	}

	return now.tv_sec;
}

static inline uint64_t
daos_getmtime_coarse(void)
{
	struct timespec tv;

	clock_gettime(CLOCK_MONOTONIC_COARSE, &tv);
	return ((uint64_t)tv.tv_sec * 1000 + tv.tv_nsec / NSEC_PER_MSEC);
}

static inline uint64_t
daos_getutime(void)
{
	struct timespec tv;

	d_gettime(&tv);
	return d_time2us(tv);
}

static inline uint64_t
daos_gettime_coarse(void)
{
	struct timespec	tv;

	clock_gettime(CLOCK_MONOTONIC_COARSE, &tv);
	return tv.tv_sec;
}

/** Function table for combsort and binary search */
typedef struct {
	void    (*so_swap)(void *array, int a, int b);
	/**
	 * For ascending order:
	 * 0	array[a] == array[b]
	 * 1	array[a] > array[b]
	 * -1	array[a] < array[b]
	 */
	int     (*so_cmp)(void *array, int a, int b);
	/** for binary search, returned value is the same as so_cmp() */
	int	(*so_cmp_key)(void *array, int i, uint64_t key);
} daos_sort_ops_t;

int daos_array_sort(void *array, unsigned int len, bool unique,
		    daos_sort_ops_t *ops);
int daos_array_find(void *array, unsigned int len, uint64_t key,
		    daos_sort_ops_t *ops);
int daos_array_find_le(void *array, unsigned int len, uint64_t key,
		       daos_sort_ops_t *ops);
int daos_array_find_ge(void *array, unsigned int len, uint64_t key,
		       daos_sort_ops_t *ops);

void daos_array_shuffle(void *arr, unsigned int len, daos_sort_ops_t *ops);

int daos_sgls_copy_ptr(d_sg_list_t *dst, int dst_nr, d_sg_list_t *src,
		       int src_nr);
int daos_sgls_copy_data_out(d_sg_list_t *dst, int dst_nr, d_sg_list_t *src,
			    int src_nr);
int daos_sgls_copy_all(d_sg_list_t *dst, int dst_nr, d_sg_list_t *src,
		       int src_nr);
int daos_sgl_copy_data_out(d_sg_list_t *dst, d_sg_list_t *src);
int daos_sgl_copy_data(d_sg_list_t *dst, d_sg_list_t *src);
int daos_sgl_alloc_copy_data(d_sg_list_t *dst, d_sg_list_t *src);
int daos_sgls_alloc(d_sg_list_t *dst, d_sg_list_t *src, int nr);
int daos_sgl_merge(d_sg_list_t *dst, d_sg_list_t *src);
daos_size_t
daos_sgl_data_len(d_sg_list_t *sgl, bool out);
daos_size_t
	    daos_sgl_out_data_len(d_sg_list_t *sgl);
daos_size_t daos_sgl_buf_size(d_sg_list_t *sgl);
daos_size_t daos_sgls_buf_size(d_sg_list_t *sgls, int nr);
daos_size_t daos_sgls_packed_size(d_sg_list_t *sgls, int nr,
				  daos_size_t *buf_size);
int
daos_sgl_buf_extend(d_sg_list_t *sgl, int idx, size_t new_size);

/** Move to next iov, it's caller's responsibility to ensure the idx boundary */
#define daos_sgl_next_iov(iov_idx, iov_off)				\
	do {								\
		(iov_idx)++;						\
		(iov_off) = 0;						\
	} while (0)
/** Get the leftover space in an iov of sgl */
#define daos_iov_left(sgl, iov_idx, iov_off)				\
	((sgl)->sg_iovs[iov_idx].iov_buf_len - (iov_off))
/** get remaining space in an iov, assuming that iov_len is used and
 * iov_buf_len is total in buf
 */
#define daos_iov_remaining(iov) ((iov).iov_buf_len > (iov).iov_len ? \
				(iov).iov_buf_len - (iov).iov_len : 0)
/**
 * Move sgl forward from iov_idx/iov_off, with move_dist distance. It is
 * caller's responsibility to check the boundary.
 */
#define daos_sgl_move(sgl, iov_idx, iov_off, move_dist)			       \
	do {								       \
		uint64_t moved = 0, step, iov_left;			       \
		if ((move_dist) <= 0)					       \
			break;						       \
		while (moved < (move_dist)) {				       \
			iov_left = daos_iov_left(sgl, iov_idx, iov_off);       \
			step = MIN(iov_left, (move_dist) - moved);	       \
			(iov_off) += step;				       \
			moved += step;					       \
			if (daos_iov_left(sgl, iov_idx, iov_off) == 0)	       \
				daos_sgl_next_iov(iov_idx, iov_off);	       \
		}							       \
		D_ASSERT(moved == (move_dist));				       \
	} while (0)

/**
 * Consume buffer of length\a size for \a sgl with \a iov_idx and \a iov_off.
 * The consumed buffer location will be returned by \a iovs and \a iov_nr.
 */
#define daos_sgl_consume(sgl, iov_idx, iov_off, size, iovs, iov_nr)	       \
	do {								       \
		uint64_t consumed = 0, step, iov_left;			       \
		uint32_t consume_idx = 0;				       \
		if ((size) <= 0)					       \
			break;						       \
		while (consumed < (size)) {				       \
			iov_left = daos_iov_left(sgl, iov_idx, iov_off);       \
			step = MIN(iov_left, (size) - consumed);	       \
			iovs[consume_idx].iov_buf =			       \
				(sgl)->sg_iovs[iov_idx].iov_buf + (iov_off);   \
			iovs[consume_idx].iov_len = step;		       \
			iovs[consume_idx].iov_buf_len = step;		       \
			consume_idx++;					       \
			(iov_off) += step;				       \
			consumed += step;				       \
			if (daos_iov_left(sgl, iov_idx, iov_off) == 0)	       \
				daos_sgl_next_iov(iov_idx, iov_off);	       \
		}							       \
		(iov_nr) = consume_idx;					       \
		D_ASSERT(consumed == (size));				       \
	} while (0)

#ifndef roundup
#define roundup(x, y)		((((x) + ((y) - 1)) / (y)) * (y))
#endif
#ifndef rounddown
#define rounddown(x, y)		(((x) / (y)) * (y))
#endif

/**
 * Request a buffer of length \a bytes_needed from the sgl starting at
 * index \a idx. The length of the resulting buffer will be the number
 * of requested bytes if available in the indexed I/O vector or the max bytes
 * that can be taken from the indexed I/O vector. The index will be incremented
 * to point to just after the buffer returned. If the end of an I/O vector is
 * reached then the index will point to the beginning of the next. It is
 * possible for the index reach past the SGL. In this case the function will
 * return true, meaning the end was reached.
 *
 * @param[in]		sgl		sgl to be read from
 * @param[in]		check_buf	if true process on the sgl buf len
					instead of iov_len
 * @param[in,out]	idx		index into the sgl to start reading from
 * @param[in]		buf_len_req	number of bytes requested
 * @param[out]		p_buf		resulting pointer to buffer
 * @param[out]		p_buf_len	length of buffer
 *
 * @return		true if end of SGL was reached
 */
bool daos_sgl_get_bytes(d_sg_list_t *sgl, bool check_buf,
			struct daos_sgl_idx *idx, size_t buf_len_req,
			uint8_t **p_buf, size_t *p_buf_len);

typedef int (*daos_sgl_process_cb)(uint8_t *buf, size_t len, void *args);
/**
 * Process bytes of an SGL. The process callback will be called for
 * each contiguous set of bytes provided in the SGL's I/O vectors.
 *
 * @param sgl		sgl to process
 * @param check_buf	if true process on the sgl buf len instead of iov_len
 * @param idx		index to keep track of what's been processed
 * @param requested_bytes		number of bytes to process
 * @param process_cb	callback function for the processing
 * @param cb_args	arguments for the callback function
 *
 * @return		Result of the callback function.
 *			Expectation is 0 is success.
 */
int daos_sgl_processor(d_sg_list_t *sgl, bool check_buf,
		       struct daos_sgl_idx *idx, size_t requested_bytes,
		       daos_sgl_process_cb process_cb, void *cb_args);

char *daos_str_trimwhite(char *str);

static inline bool
daos_iov_empty(d_iov_t *iov)
{
	return iov == NULL || iov->iov_buf == NULL || iov->iov_len == 0;
}

int daos_iov_copy(d_iov_t *dst, d_iov_t *src);
int daos_iov_alloc(d_iov_t *iov, daos_size_t size, bool set_full);
void daos_iov_free(d_iov_t *iov);
bool daos_iov_cmp(d_iov_t *iov1, d_iov_t *iov2);
void daos_iov_append(d_iov_t *iov, void *buf, uint64_t buf_len);

#define daos_key_match(key1, key2)	daos_iov_cmp(key1, key2)

#if !defined(container_of)
/* given a pointer @ptr to the field @member embedded into type (usually
 *  * struct) @type, return pointer to the embedding instance of @type.
 */
# define container_of(ptr, type, member)		\
	 ((type *)((char *)(ptr) - (char *)(&((type *)0)->member)))
#endif

#ifndef offsetof
# define offsetof(typ, memb)	((long)((char *)&(((typ *)0)->memb)))
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#ifndef MIN
# define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
# define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

#ifndef min
#define min(x, y) ((x) < (y) ? (x) : (y))
#endif

#ifndef max
#define max(x, y) ((x) > (y) ? (x) : (y))
#endif

#ifndef min_t
#define min_t(type, x, y) \
	     ({ type __x = (x); type __y = (y); __x < __y ? __x : __y; })
#endif
#ifndef max_t
#define max_t(type, x, y) \
	     ({ type __x = (x); type __y = (y); __x > __y ? __x : __y; })
#endif

/* byte swapper */
#define D_SWAP16(x)	bswap_16(x)
#define D_SWAP32(x)	bswap_32(x)
#define D_SWAP64(x)	bswap_64(x)
#define D_SWAP16S(x)	do { *(x) = D_SWAP16(*(x)); } while (0)
#define D_SWAP32S(x)	do { *(x) = D_SWAP32(*(x)); } while (0)
#define D_SWAP64S(x)	do { *(x) = D_SWAP64(*(x)); } while (0)

/**
 * Convert system errno to DER_* variant. Default error code for any non-defined
 * system errnos is DER_MISC (miscellaneous error).
 *
 * \param[in] err	System error code
 *
 * \return		Corresponding DER_* error code
 */
static inline int
daos_errno2der(int err)
{
	if (err < 0) {
		D_ERROR("error < 0 (%d)\n", err);
		return -DER_UNKNOWN;
	}

	switch (err) {
	case 0:			return -DER_SUCCESS;
	case EPERM:
	case EACCES:		return -DER_NO_PERM;
	case ENOMEM:		return -DER_NOMEM;
	case EDQUOT:
	case ENOSPC:		return -DER_NOSPACE;
	case EEXIST:		return -DER_EXIST;
	case ENOENT:		return -DER_NONEXIST;
	case ECANCELED:		return -DER_CANCELED;
	case EBUSY:		return -DER_BUSY;
	case EOVERFLOW:		return -DER_OVERFLOW;
	case EBADF:		return -DER_NO_HDL;
	case ENOSYS:		return -DER_NOSYS;
	case ETIMEDOUT:		return -DER_TIMEDOUT;
	case EWOULDBLOCK:	return -DER_AGAIN;
	case EPROTO:		return -DER_PROTO;
	case EINVAL:		return -DER_INVAL;
	case ENOTDIR:		return -DER_NOTDIR;
	case EIO:		return -DER_IO;
	case EINPROGRESS:
		return -DER_INPROGRESS;
	case ENOTSUP:
		return -DER_NOTSUPPORTED;
	case EFAULT:
	case ENXIO:
	case ENODEV:
	default:		return -DER_MISC;
	}
}

/**
 * Convert DER_ errno to system variant. Default error code for any non-defined
 * DER_ errnos is EIO (Input/Output error).
 *
 * \param[in] err	DER_ error code
 *
 * \return		Corresponding system error code
 */
static inline int
daos_der2errno(int err)
{
	if (err > 0) {
		D_ERROR("error > 0 (%d)\n", err);
		return EINVAL;
	}

	switch (err) {
	case -DER_SUCCESS:	return 0;
	case -DER_NO_PERM:
	case -DER_EP_RO:
	case -DER_EP_OLD:
	case -DER_CONT_DESTROYING:
		return EPERM;
	case -DER_ENOENT:
	case -DER_NONEXIST:	return ENOENT;
	case -DER_INVAL:
	case -DER_NOTYPE:
	case -DER_NOSCHEMA:
	case -DER_NOLOCAL:
	case -DER_NO_HDL:
	case -DER_IO_INVAL:	return EINVAL;
	case -DER_KEY2BIG:
	case -DER_REC2BIG:	return E2BIG;
	case -DER_EXIST:	return EEXIST;
	case -DER_UNREACH:	return EHOSTUNREACH;
	case -DER_NOSPACE:	return ENOSPC;
	case -DER_ALREADY:	return EALREADY;
	case -DER_DOS:
	case -DER_NOMEM:	return ENOMEM;
	case -DER_TIMEDOUT:	return ETIMEDOUT;
	case -DER_BUSY:
	case -DER_EQ_BUSY:	return EBUSY;
	case -DER_AGAIN:	return EAGAIN;
	case -DER_PROTO:	return EPROTO;
	case -DER_IO:		return EIO;
	case -DER_CANCELED:	return ECANCELED;
	case -DER_OVERFLOW:	return EOVERFLOW;
	case -DER_BADPATH:
	case -DER_NOTDIR:	return ENOTDIR;
	case -DER_STALE:	return ESTALE;
	case -DER_TX_RESTART:	return ERESTART;
	case -DER_INPROGRESS:
		return EINPROGRESS;
	case -DER_NOTSUPPORTED:
		return ENOTSUP;
	default:		return EIO;
	}
};

static inline bool
daos_crt_network_error(int err)
{
	return err == -DER_HG || err == -DER_UNREACH || err == -DER_CANCELED ||
	       err == -DER_NOREPLY || err == -DER_OOG;
}

/** See crt_quiet_error. */
static inline bool
daos_quiet_error(int err)
{
	return crt_quiet_error(err);
}

#define daos_rank_list_dup		d_rank_list_dup
#define daos_rank_list_dup_sort_uniq	d_rank_list_dup_sort_uniq
#define daos_rank_list_filter		d_rank_list_filter
#define daos_rank_list_merge		d_rank_list_merge
#define daos_rank_list_alloc		d_rank_list_alloc
#define daos_rank_list_copy		d_rank_list_copy
#define daos_rank_list_shuffle		d_rank_list_shuffle
#define daos_rank_list_sort		d_rank_list_sort
#define daos_rank_list_find		d_rank_list_find
#define daos_rank_list_identical	d_rank_list_identical
#define daos_rank_in_rank_list		d_rank_in_rank_list
#define daos_rank_list_append		d_rank_list_append

void
daos_fail_loc_set(uint64_t id);
void
daos_fail_loc_reset(void);
void
daos_fail_value_set(uint64_t val);
void
daos_fail_num_set(uint64_t num);
uint64_t
daos_shard_fail_value(uint16_t *shards, int nr);
bool
daos_shard_in_fail_value(uint16_t shard);
int
daos_fail_check(uint64_t id);

uint64_t
daos_fail_value_get(void);

int
daos_fail_init(void);
void
daos_fail_fini(void);

/**
 * DAOS FAIL Mask
 *
 * fail loc 0-24
 *      [0-16] fail id
 *      [16-24] fail group id used to index in cart injection array.
 * fail mode 24-32
 * unused 32-64
 **/

#define DAOS_FAIL_MASK_LOC	(0x000000ffff)

/* fail mode */
#define DAOS_FAIL_ONCE		0x1000000
#define DAOS_FAIL_SOME		0x2000000
#define DAOS_FAIL_ALWAYS	0x4000000

#define DAOS_FAIL_ID_MASK    0xffffff
#define DAOS_FAIL_GROUP_MASK 0xff0000
#define DAOS_FAIL_GROUP_SHIFT 16

enum {
	DAOS_FAIL_UNIT_TEST_GROUP = 1,
	DAOS_FAIL_SYS_TEST_GROUP = 2,
	DAOS_FAIL_MAX_GROUP
};

#define DAOS_FAIL_ID_GET(fail_loc)	(fail_loc & DAOS_FAIL_ID_MASK)

#define DAOS_FAIL_UNIT_TEST_GROUP_LOC	\
		(DAOS_FAIL_UNIT_TEST_GROUP << DAOS_FAIL_GROUP_SHIFT)

#define DAOS_FAIL_SYS_TEST_GROUP_LOC \
		(DAOS_FAIL_SYS_TEST_GROUP << DAOS_FAIL_GROUP_SHIFT)

#define DAOS_FAIL_GROUP_GET(fail_loc)	\
		((fail_loc & DAOS_FAIL_GROUP_MASK) >> DAOS_FAIL_GROUP_SHIFT)

#define DAOS_SHARD_OBJ_UPDATE_TIMEOUT	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x01)
#define DAOS_SHARD_OBJ_FETCH_TIMEOUT	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x02)
#define DAOS_SHARD_OBJ_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x03)
#define DAOS_OBJ_UPDATE_NOSPACE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x04)
#define DAOS_SHARD_OBJ_RW_CRT_ERROR	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x05)
#define DAOS_OBJ_REQ_CREATE_TIMEOUT	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x06)
#define DAOS_SHARD_OBJ_UPDATE_TIMEOUT_SINGLE	\
					(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x07)
#define DAOS_OBJ_SPECIAL_SHARD		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x08)
#define DAOS_OBJ_TGT_IDX_CHANGE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x09)

#define DAOS_REBUILD_DROP_SCAN	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0a)
#define DAOS_REBUILD_NO_HDL	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0b)
#define DAOS_REBUILD_DROP_OBJ	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0c)
#define DAOS_REBUILD_UPDATE_FAIL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0d)
#define DAOS_REBUILD_STALE_POOL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0e)
#define DAOS_REBUILD_TGT_IV_UPDATE_FAIL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x0f)
#define DAOS_REBUILD_TGT_START_FAIL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10)
#define DAOS_REBUILD_DISABLE	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11)
#define DAOS_REBUILD_TGT_SCAN_HANG (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12)
#define DAOS_REBUILD_TGT_REBUILD_HANG (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x13)
#define DAOS_REBUILD_HANG (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x14)
#define DAOS_REBUILD_TGT_SEND_OBJS_FAIL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x15)
#define DAOS_REBUILD_NO_REBUILD (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x16)
#define DAOS_REBUILD_NO_UPDATE (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x17)
#define DAOS_REBUILD_TGT_NOSPACE (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x18)
#define DAOS_REBUILD_DELAY	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x19)

#define DAOS_RDB_SKIP_APPENDENTRIES_FAIL (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x1a)
#define DAOS_FORCE_REFRESH_POOL_MAP	  (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x1b)
#define DAOS_RDB_FAIL_MODIFY_REPLICAS     (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x1c)

#define DAOS_FORCE_CAPA_FETCH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x1e)
#define DAOS_FORCE_PROP_VERIFY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x1f)

/** These faults simulate corruption over the network. Can be set on the client
 * or server side.
 */
#define DAOS_CSUM_CORRUPT_UPDATE	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x20)
#define DAOS_CSUM_CORRUPT_FETCH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x21)
#define DAOS_CSUM_CORRUPT_UPDATE_AKEY	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x22)
#define DAOS_CSUM_CORRUPT_FETCH_AKEY	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x23)
#define DAOS_CSUM_CORRUPT_UPDATE_DKEY	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x24)
#define DAOS_CSUM_CORRUPT_FETCH_DKEY	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x25)

/** This fault simulates corruption on disk. Must be set on server side. */
#define DAOS_CSUM_CORRUPT_DISK		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x26)
/**
 * This fault simulates shard open failure. Can be used to test EC degraded
 * update/fetch.
 */
#define DAOS_FAIL_SHARD_OPEN		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x27)
/**
 * This fault simulates the EC aggregation boundary (agg_eph_boundry) moved
 * ahead, in that case need to redo the degraded fetch.
 */
#define DAOS_FAIL_AGG_BOUNDRY_MOVED	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x28)
/**
 * This fault simulates the EC parity epoch difference in EC data recovery.
 */
#define DAOS_FAIL_PARITY_EPOCH_DIFF	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x29)
#define DAOS_FAIL_SHARD_NONEXIST	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2a)
#define DAOS_REBUILD_ADMIN_STOP_RECLAIM   (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2b)
/** Fail to defer the checksum verification of a fetch reply (client side) */
#define DAOS_CSUM_VERIFY_DEFER_FAIL       (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2c)
#define DAOS_REBUILD_EC_PAUSE_HANG        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2d)

#define DAOS_DTX_DELAY_ABORT              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2e)
#define DAOS_DTX_LEADER_SWITCH            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x2f)
#define DAOS_DTX_COMMIT_SYNC		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x30)
#define DAOS_DTX_LEADER_ERROR		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x31)
#define DAOS_DTX_NONLEADER_ERROR	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x32)
#define DAOS_DTX_LOST_RPC_REQUEST	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x33)
#define DAOS_DTX_LOST_RPC_REPLY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x34)
#define DAOS_DTX_LONG_TIME_RESEND	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x35)
#define DAOS_DTX_RESTART		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x36)
#define DAOS_DTX_NO_READ_TS		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x37)
#define DAOS_DTX_SPEC_EPOCH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x38)
#define DAOS_DTX_STALE_PM		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x39)
#define DAOS_DTX_FAIL_IO		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x3a)
#define DAOS_DTX_START_EPOCH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x3b)
#define DAOS_DTX_NO_BATCHED_CMT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x3d)

/*
 * Server: do not mark the DTX as committable, do not add into CoS cache,
 * and do not commit object punch synchronously.
 * Client: force the collective path for object punch, and use shard 0 as
 * the DTX leader for collective punch.
 */
#define DAOS_DTX_NO_COMMITTABLE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x3e)
#define DAOS_DTX_MISS_COMMIT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x3f)

#define DAOS_VC_DIFF_REC		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x40)
#define DAOS_VC_DIFF_DKEY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x41)
#define DAOS_VC_LOST_DATA		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x42)
#define DAOS_VC_LOST_REPLICA		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x43)

#define DAOS_DTX_MISS_ABORT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x44)
#define DAOS_DTX_SPEC_LEADER		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x45)
#define DAOS_DTX_SRV_RESTART		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x46)
#define DAOS_DTX_NO_RETRY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x47)
#define DAOS_DTX_RESEND_DELAY1		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x48)
#define DAOS_DTX_UNCERTAIN		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x49)
#define DAOS_DTX_RESYNC_DELAY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4a)
#define DAOS_DTX_FAIL_COMMIT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4b)

#define DAOS_OBJ_SYNC_RETRY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4c)
#define DAOS_OBJ_COLL_SPARSE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4d)

#define DAOS_DTX_RESEND_NONLEADER         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4e)
#define DAOS_DTX_NOSPACE_NOREFRESH        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x4f)

#define DAOS_NVME_FAULTY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x50)
#define DAOS_NVME_WRITE_ERR		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x51)
#define DAOS_NVME_READ_ERR		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x52)
#define DAOS_NVME_ALLOCBUF_ERR		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x53)	/* deprecated */
#define DAOS_NVME_WAL_TX_LOST		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x54)
/* bio_copy_prep() yields with both buffers held, fail value: for how long, in microseconds */
#define DAOS_NVME_COPY_YIELD              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x55)

/** Fail the pool map update which completes a rebuild (PS leader) */
#define DAOS_REBUILD_FINISH_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x56)
/** Fail the pool map update which reverts a failed rebuild (PS leader) */
#define DAOS_REBUILD_REVERT_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x57)

#define DAOS_POOL_CREATE_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x60)
#define DAOS_POOL_DESTROY_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x61)
#define DAOS_POOL_CONNECT_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x62)
#define DAOS_POOL_DISCONNECT_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x63)
#define DAOS_POOL_QUERY_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x64)
#define DAOS_CONT_DESTROY_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x65)
#define DAOS_CONT_CLOSE_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x66)
#define DAOS_CONT_QUERY_FAIL_CORPC	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x67)
#define DAOS_CONT_OPEN_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x68)
#define DAOS_POOL_FAIL_MAP_REFRESH	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x69)
#define DAOS_CONT_G2L_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6a)
#define DAOS_POOL_CREATE_FAIL_STEP_UP	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6b)
#define DAOS_MD_OP_PASS_NOREPLY           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6c)
#define DAOS_MD_OP_FAIL_NOREPLY           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6d)
#define DAOS_MD_OP_PASS_NOREPLY_NEWLDR    (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6e)
#define DAOS_MD_OP_FAIL_NOREPLY_NEWLDR    (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x6f)

/** interoperability failure inject */
#define FLC_SMD_DF_VER			(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x70)
#define FLC_POOL_DF_VER			(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x71)
#define DAOS_FAIL_LOST_REQ		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x72)
#define DAOS_POOL_UPGRADE_CONT_ABORT	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x73)
#define DAOS_POOL_FAIL_MAP_REFRESH_SERIOUSLY \
					(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x74)
#define DAOS_CONT_DESTROY_FAIL_POST_NEWLDR (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x75)

#define DAOS_SHARD_OBJ_RW_DROP_REPLY (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x80)
#define DAOS_OBJ_FETCH_DATA_LOST	(DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x81)
#define DAOS_OBJ_TRY_SPECIAL_SHARD	(DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x82)
#define DAOS_OBJ_EC_AGG_LEADER_DIFF	(DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x83)
/**
 * This fault makes the shard fetch replies of an EC single value race: a shard
 * holding a record of fail_value bytes delays its bulk transfer, and every
 * shard delays its reply after the bulk transfer. A shard holding a stale cell
 * of an overwritten record is then handled by the client after the data of the
 * newer record landed in the shared fetch buffer, but before the reply that
 * exposes the record size conflict.
 */
#define DAOS_OBJ_EC_SINGV_FETCH_RACE       (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x84)
/**
 * Same as DAOS_OBJ_EC_SINGV_FETCH_RACE, and the shard holding a record of
 * fail_value bytes fails the fetch with -DER_TIMEDOUT after its bulk transfer:
 * its data landed in the shared fetch buffer, but the client does not get the
 * record size it holds.
 */
#define DAOS_OBJ_EC_SINGV_FETCH_RACE_FAIL  (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x85)
/**
 * Reverse of DAOS_OBJ_EC_SINGV_FETCH_RACE for the reply order: the shard holding
 * a record of fail_value bytes transfers its data first and replies last, the
 * other shards transfer later and reply earlier. The data of the other shards
 * is then on top of that record in the shared fetch buffer, and their replies
 * are handled before the reply that tells its size.
 */
#define DAOS_OBJ_EC_SINGV_FETCH_RACE_REPLY (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x86)
/**
 * An update is held on the target after it is stored there, with its DTX not committed, as
 * long as this is set.
 */
#define DAOS_OBJ_UPDATE_HANG               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x87)
/**
 * Hold an update of the object whose low OID is the fail value on a non-leader target, after
 * the pool map version check and before its DTX starts, until a reclaim has scanned its
 * container there. Then the update fails with:
 * - -DER_NOTAPPLICABLE: no such scan in time;
 * - -DER_NOTREPLICA: it was rejected for its pool map version.
 * Otherwise it goes on as usual. Success of the update does not prove that the held update
 * was stored, it may have failed for its epoch and been retried: see the engine log.
 */
#define DAOS_OBJ_ATTACH_HANG               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x88)
/**
 * Move the modification fence of the VOS pool to the fail value while a DTX begins its local
 * transaction, after the first check of the fence: as if umem_tx_begin() yielded for the WAL
 * space and the fence was set meanwhile.
 */
#define DAOS_VOS_TX_BEGIN_FENCE            (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x89)
/** the iteration of a VOS aggregation ends with -DER_BUSY, as on a conflict with a discard */
#define DAOS_VOS_AGG_BUSY                  (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x8a)

#define DAOS_VOS_AGG_RANDOM_YIELD	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x90)
#define DAOS_VOS_AGG_MW_THRESH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x91)
#define DAOS_VOS_NON_LEADER		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x92)
#define DAOS_VOS_AGG_BLOCKED		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x93)

#define DAOS_VOS_GC_CONT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x94)
#define DAOS_VOS_GC_CONT_NULL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x95)

#define DAOS_OBJ_SKIP_PARITY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x96)
#define DAOS_OBJ_FORCE_DEGRADE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x97)
#define DAOS_FORCE_EC_AGG		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x98)
#define DAOS_FORCE_EC_AGG_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x99)
#define DAOS_FORCE_EC_AGG_PEER_FAIL	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9a)
#define DAOS_FAIL_TX_CONVERT		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9b)
#define DAOS_REBUILD_OBJ_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9c)
#define DAOS_FAIL_POOL_CREATE_VERSION	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9d)
#define DAOS_FORCE_OBJ_UPGRADE		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9e)
#define DAOS_OBJ_FAIL_NVME_IO		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x9f)

#define DAOS_POOL_EVICT_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa0)
#define DAOS_POOL_RFCHECK_FAIL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa1)
#define DAOS_POOL_REINT_SLOW            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa2)
#define DAOS_CONT_DESTROY_FAIL_POST        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa3)
#define DAOS_POOL_TGT_UPDATE_SKIP_RF_CHECK (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa5)
/** Delay a replicated service replica creation (RSVC_START handler) by the fail value in ms */
#define DAOS_RSVC_CREATE_SLOW              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa6)
/** Delay a pool target destroy (MGMT_TGT_DESTROY handler) by the fail value in ms */
#define DAOS_MGMT_TGT_DESTROY_SLOW         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa7)
/* target stops raising its EC aggregation boundary (stale puller epoch) */
#define DAOS_CONT_EC_BOUNDARY_FREEZE       (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa8)
/* Poison memory on free to expose use-after-free bugs */
#define DAOS_MEM_PMEM_FREE_POISON          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xa9)
/* cap the EC aggregation upper bound at the epoch given by fail_value */
#define DAOS_CONT_EC_AGG_EPOCH_MAX         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xaa)
/* Convert update to internal TX, then restart the convert TX via stale pool map check */
#define DAOS_FAIL_TX_CONVERT_RESTART       (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xab)

#define DAOS_COLL_DTX_RESYNC_NONEXIST      (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xac)
/* Fail the container recovery on a target to be reintegrated (POOL_RECOV_CONT handler) */
#define DAOS_POOL_RECOV_CONT_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xad)
/* Fail the pool target create on a rank (MGMT_TGT_CREATE handler) */
#define DAOS_MGMT_TGT_CREATE_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xae)

#define DAOS_CHK_CONT_ORPHAN		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb0)
#define DAOS_CHK_CONT_BAD_LABEL		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb1)
#define DAOS_CHK_LEADER_BLOCK		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb2)
#define DAOS_CHK_LEADER_FAIL_REGPOOL	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb3)
#define DAOS_CHK_PS_NOTIFY_LEADER	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb4)
#define DAOS_CHK_PS_NOTIFY_ENGINE	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb5)
#define DAOS_CHK_SYNC_ORPHAN_PROCESS	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb6)
#define DAOS_CHK_FAIL_REPORT_POOL1	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb7)
#define DAOS_CHK_FAIL_REPORT_POOL2	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb8)
#define DAOS_CHK_ENGINE_DEATH		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xb9)
#define DAOS_CHK_VERIFY_CONT_SHARDS     (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xba)
#define DAOS_CHK_ORPHAN_POOL_SHARD        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xbb)
#define DAOS_CHK_REPORT_FAILURE            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xbc)

/* vos_fetch_begin() sees a gang address on a listed array extent, as in a corrupted VOS */
#define DAOS_VOS_GANG_RECX                 (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xc0)

#define DAOS_MGMT_FAIL_CREATE_QUERY       (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0xe0)

/* WAL && checkpoint failure inject */
#define DAOS_WAL_NO_REPLAY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x100)
#define DAOS_WAL_FAIL_REPLAY		(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x101)
#define DAOS_MEM_FAIL_CHECKPOINT	(DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x102)
/*
 * For the dkey of the fail value (its first byte), by the second byte: 1, the migration has no
 * epoch to write it back at; 2, it has one above its epoch range; 3, the akey in the middle of
 * its inline batch is taken as not fetched.
 */
#define DAOS_REBUILD_WR_EPOCH              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x103)
/**
 * The scan of a rebuild reports an object which is covered by a punch as punched at
 * DAOS_EPOCH_MAX, as the engines did which reported the upper bound of their scan
 */
#define DAOS_REBUILD_SCAN_MAX_PUNCH        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x104)
/** A preparation job (POOL_TGT_PREP) finds a DTX which it has to wait for, while it is set */
#define DAOS_POOL_PREP_DTX_BUSY            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x106)
/** The request of a preparation job for its grant fails with -DER_IO: it is not known granted */
#define DAOS_POOL_PREP_GRANT_DROP          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x107)
/** A preparation job fails before it resets a stable epoch or discards anything */
#define DAOS_POOL_PREP_RESET_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x108)
/** The discard ULT of a pool fails with -DER_IO after it discarded its targets */
#define DAOS_POOL_TGT_DISCARD_FAIL         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x109)
/** A preparation job finds that the containers of its targets are not those of its plan */
#define DAOS_POOL_PREP_DIR_CHANGED         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10a)
/** The pool shard of a target is taken as one without storage where it is checked before use */
#define DAOS_POOL_CHILD_UNUSABLE           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10b)
/** The discard ULT of a pool finds its pool stopping when it starts to run */
#define DAOS_POOL_TGT_DISCARD_STOPPING     (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10c)
/** A preparation job fails the check of what its discard left, after the check itself passed */
#define DAOS_POOL_PREP_VERIFY_FAIL         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10d)
/** The change of the container directory cannot be counted: the create or destroy fails */
#define DAOS_POOL_CONT_DIR_FAIL            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10e)
/** a migration finds nothing known of the preparation of its target, as after a restart */
#define DAOS_POOL_PREP_RES_LOST            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x10f)
/** the storage of a target is of another generation whenever it is asked for */
#define DAOS_POOL_CHILD_REOPENED           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x110)
/** only for the discard of a preparation: the storage of its target is of another generation */
#define DAOS_POOL_DISCARD_REOPENED         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x111)
/**
 * Aggregation rounds of the engine are held, and what became of them is asserted, by the fail
 * value: DAOS_POOL_AGG_HOLD_*.
 */
#define DAOS_POOL_AGG_HOLD                 (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x112)
enum {
	/** a round which may start waits before it enters, until the value changes */
	DAOS_POOL_AGG_HOLD_BEFORE = 0,
	/** the rounds which waited go on; one which is let in although its gate refuses asserts */
	DAOS_POOL_AGG_HOLD_RELEASE = 1,
	/** assert that a round of the target waited and was then not let in */
	DAOS_POOL_AGG_HOLD_REFUSED = 2,
	/** a round which entered waits until a preparation found the target busy with it */
	DAOS_POOL_AGG_HOLD_AFTER = 3,
	/** assert that a preparation found the target busy with a round */
	DAOS_POOL_AGG_HOLD_WAITED = 4,
	/**
	 * this value and the ones after it: every round is let in, as on an engine which was
	 * cut off and has the pool map of before its rank was excluded
	 */
	DAOS_POOL_AGG_HOLD_LET_IN = 5,

	/**
	 * count the rounds which were ready to go beyond the global stable epoch of their
	 * container and were cut at it; a range above it which is given to a round asserts
	 */
	DAOS_POOL_AGG_HOLD_CUT = 6,
	/** assert that an EC round of the target was counted by the above */
	DAOS_POOL_AGG_HOLD_WAS_CUT = 7,
};
/**
 * A target which refuses the work of older rebuilds, see ds_pool_child_rebuild_enter(),
 * takes every rebuild to be an older one.
 */
#define DAOS_POOL_REBUILD_OLD              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x113)
/**
 * The pool children of the rank are stopped, which waits until nothing uses them, and
 * started again on the VOS pools they had, at the point of a preparation job which is the
 *fail value: 1 before its first step, 2 after it recovered the containers, 4 before the
 * result of its discard is recorded. Value 3: the pool child of one target, before the
 * discard of the job looks it up. Values 5 and 6: as 1, and each start waits, before it
 * opens anything, until the fail value is changed; if it is changed to 7 one start fails,
 * and is tried a second time.
 */
#define DAOS_POOL_CHILD_RESTART            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x114)
/**
 * With the fail value 1: the first properties of a pool which arrive on the engine are
 * held while they are applied, after their generation was published, and the fail value
 * becomes 2. They go on when the fault injection is cleared.
 */
#define DAOS_POOL_PROP_HOLD                (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x115)
/** The lookup of whether a pool is enabled for the incremental reintegration fails. */
#define DAOS_POOL_ENABLED_READ_FAIL        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x116)
/**
 * On the pool service leader, what a preparation tells its targets by container. The low 32
 * bits of the fail value: the container whose UUID begins with them is told "in full". Bits
 * 32 to 47: the policy sequence of the preparation. Bit 63: an attempt whose ranks all
 * replied is given up with -DER_IO, nothing is committed.
 */
#define DAOS_POOL_PREP_CONT_FULL           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x117)
/**
 * A target which gets an EC aggregation request takes its global stable epoch to be zero
 * (value 0) or a minute lower than it is (another value).
 */
#define DAOS_OBJ_EC_AGG_PEER_STABLE        (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x118)
/** an EC aggregation round which iterated without an error is taken to have conflicted */
#define DAOS_OBJ_EC_AGG_BUSY               (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x119)
#define DAOS_OBJ_SLOT_LOOKUP_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11a)
/** The slot of an object in a migration: its insert, the delete from the queue, its lookup */
#define DAOS_OBJ_SLOT_INSERT_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11b)
#define DAOS_OBJ_SLOT_DELETE_FAIL          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11c)
/**
 * Fail the migration of a dkey of one byte, whose value is the fail value, with -DER_STALE.
 * It fails three seconds later, so that the other dkeys of the object are migrated.
 */
#define DAOS_REBUILD_DKEY_FAIL             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11d)
/** The migration of an object waits before it replays the punch of the object */
#define DAOS_REBUILD_PUNCH_REPLAY_HANG     (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11e)
/**
 * An engine answers as one which does not know the opcode: the notice to stop a rebuild
 * (value 1), or a migration request with a leader term (2). Value 3: the notice to stop fails
 * with another error (-DER_HG).
 */
#define DAOS_REBUILD_OPC_UNREG             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x11f)
/**
 * Fail the migration of an object of a container with snapshots with -DER_STALE, after its
 * snapshots are migrated and before what is newer than its last snapshot is. It fails three
 * seconds later, so that what was pulled of the snapshots is written.
 */
#define DAOS_REBUILD_OBJ_HEAD_FAIL         (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x120)
/**
 * A migration request of a strict execution is sent with the leader term of another
 * execution (value 0), without a term (1), or as one of an execution which is not strict (2).
 */
#define DAOS_REBUILD_MIGRATE_TERM          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x121)
/**
 * The migration of a replicated object enumerates it from the shard which is the fail value, in
 * place of the leader of its group.
 */
#define DAOS_REBUILD_ENUM_SHARD            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x122)
/**
 * A migration request which was let in waits before it queues what it brought, while the
 * fail value is 1. With DAOS_FAIL_ONCE: the first request only.
 */
#define DAOS_REBUILD_ENQ_HOLD              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x123)
/**
 * Hold the migration of a dkey of one byte, whose value is the fail value, until the migration
 * is aborted or this is cleared. The other dkeys of the object are migrated.
 */
#define DAOS_REBUILD_DKEY_HANG             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x124)
/** Fail the creation of the migration state of a pool on a target with -DER_STALE */
#define DAOS_MIGRATE_TLS_CREATE_FAIL       (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x125)
/**
 * An engine forgets, once, what it was told of the properties of a pool, when a scan which
 * is not strict arrives: as an engine whose pool was just started, or which missed them.
 */
#define DAOS_POOL_PROP_FORGET              (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x126)
/**
 * On the pool service leader: the last report of the rank of the low 16 bits of the fail
 * value is not known; with bit 0x10000 the transaction which records the debt fails.
 */
#define DAOS_REBUILD_INCOMPLETE            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x127)
/**
 * An object which a scan hands to another target of its rank waits before it is given to the
 * migration, while the fail value is 0. Then, by the value: 1 it goes on, 2 it fails, 3 it
 * is dropped as if the migration was being shut down.
 */
#define DAOS_REBUILD_LOCAL_HOLD            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x128)
/**
 * On a rank: the tracker of a strict execution which was granted takes another instance,
 * once, and applies again, as a second tracker of the execution would.
 */
#define DAOS_REBUILD_NEW_INSTANCE          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x129)
/** the cleanup of a rebuild which completed is not scheduled */
#define DAOS_REBUILD_NO_CLEANUP            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12a)
/**
 * On the pool service leader: a rebuild whose targets kept their data finds a snapshot when
 * it is about to be opened for its ranks.
 */
#define DAOS_REBUILD_OPEN_SNAP             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12b)
/** an engine which prepared a strict scan takes a leader of a later term to have been heard of */
#define DAOS_REBUILD_PREP_STALE            (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12c)
/**
 * The scan of a cleanup which starts while this is set waits on its target, before it looks
 * at anything: while it is set, and then while DAOS_REBUILD_DKEY_HANG is set with bit 0x100
 * in its fail value. A cleanup which starts then is not held.
 */
#define DAOS_REBUILD_RECLAIM_HOLD          (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12d)
/**
 * A scan is sent with the leader term before the one of its leader (value 1), with the term
 * 0 (2), or with the generation before its own (3).
 */
#define DAOS_REBUILD_SCAN_TERM             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12e)
/**
 * A rebuild task waits before it does anything, while the fail_loc is set. Bits of the
 *value: 1 the evaluation of a reintegration does not look for rebuild tasks either, 2 only
 * the cleanup tasks wait, 4 the cleanup of a rebuild which completes is not scheduled (as
 * DAOS_REBUILD_NO_CLEANUP).
 */
#define DAOS_REBUILD_TASK_HOLD             (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x12f)
/**
 * A strict execution is created as on an engine whose pool was just started: not confirmed
 * by the pool service leader. With the fail value 1 the answers of the leader to its reports
 * do not confirm it either, while that is set.
 */
#define DAOS_REBUILD_UNCONFIRMED           (DAOS_FAIL_UNIT_TEST_GROUP_LOC | 0x130)

/** DLCK fault injection */
#define DLCK_DECOMMISSIONED_00             (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x100)
#define DLCK_FAULT_GETGRNAM                (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x101)
#define DLCK_MOCK_NO_DAOS_SERVER_GROUP     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x102)
#define DLCK_FAULT_GETGROUPS               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x103)
#define DLCK_MOCK_NOT_IN_DAOS_SERVER_GROUP (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x104)
#define DLCK_FAULT_CREATE_LOG_DIR          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x105)
#define DLCK_FAULT_CREATE_POOL_DIR         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x106)
#define DLCK_FAULT_ENGINE_START            (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x107)
#define DLCK_FAULT_ENGINE_EXEC             (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x108)
#define DLCK_FAULT_ENGINE_JOIN             (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x109)
#define DLCK_FAULT_POOL_PREALLOCATE        (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10a)
#define DLCK_FAULT_POOL_PATH_ALLOC         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10b)
#define DLCK_FAULT_POOL_NVME_HEALTH        (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10c)
#define DLCK_FAULT_POOL_OPEN_BIO           (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10d)
#define DLCK_FAULT_POOL_OPEN_UMEM          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10e)
#define DLCK_FAULT_POOL_OPEN_MAGIC         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x10f)
#define DLCK_FAULT_POOL_OPEN_VERSION       (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x110)
#define DLCK_FAULT_POOL_OPEN_UUID          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x111)
#define DLCK_FAULT_CONT_DOES_NOT_EXIST     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x112)

/** Pool open fault injection */
#define DAOS_FAULT_POOL_NVME_HEALTH       (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x200)
#define DAOS_FAULT_POOL_OPEN_BIO          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x201)
#define DAOS_FAULT_POOL_OPEN_UMEM         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x202)
#define DAOS_FAULT_POOL_OPEN_MAGIC        (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x203)
#define DAOS_FAULT_POOL_OPEN_VERSION      (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x204)
#define DAOS_FAULT_POOL_OPEN_UUID         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x205)
#define DAOS_FAULT_BTREE_OPEN_INV_CLASS   (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x206)
#define DAOS_FAULT_BTREE_OPEN_UNREG_CLASS (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x207)
#define DAOS_FAULT_BTREE_FEATURES         (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x208)
#define DAOS_FAULT_POOL_EXT_PADDING       (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x209)
#define DAOS_FAULT_POOL_EXT_RESERVED      (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20a)
#define DAOS_FAULT_CONT_TREE_INV_CLASS     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20b)
#define DAOS_FAULT_CONT_TREE_UNREG_CLASS   (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20c)
#define DAOS_FAULT_CONT_TREE_FEATURES      (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20d)
#define DAOS_FAULT_GC_TREE_INV_CLASS       (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20e)
#define DAOS_FAULT_GC_TREE_UNREG_CLASS     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x20f)
#define DAOS_FAULT_GC_TREE_FEATURES        (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x210)

/** Container open fault injection */
#define DAOS_FAULT_CONT_DOES_NOT_EXIST     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x300)
#define DAOS_FAULT_CONT_OPEN_UUID          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x301)
#define DAOS_FAULT_CONT_INV_PAD            (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x302)
#define DAOS_FAULT_CONT_INV_USED           (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x303)
#define DAOS_FAULT_CONT_INV_RESERV_UPGRADE (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x304)
#define DAOS_FAULT_DBD_MAGIC               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x305)
#define DAOS_FAULT_DAE_INV_FLAGS           (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x306)
#define DAOS_FAULT_DAE_ALLOC               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x307)
#define DAOS_FAULT_DBD_COUNT               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x308)
#define DAOS_FAULT_OBJ_ILOG_MAGIC          (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x309)

/** DDB fault injection */
#define DDB_CSUM_NR_INJECT                 (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x400)
#define DDB_CSUM_NO_DATA_INJECT            (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x401)
#define DDB_CSUM_CHUNK_NR_INJECT           (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x402)
#define DDB_CSUM_SNAPSHOT_NOMEM_INJECT     (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x403)
#define DDB_CSUM_TYPE_INJECT               (DAOS_FAIL_SYS_TEST_GROUP_LOC | 0x404)

#define DAOS_DTX_SKIP_PREPARE		DAOS_DTX_SPEC_LEADER

#define DAOS_FAIL_CHECK(id) daos_fail_check(id)

static inline int __is_po2(unsigned long long val)
{
	return !(val & (val - 1));
}

#define IS_PO2(val)	__is_po2((unsigned long long)(val))

bool daos_file_is_dax(const char *pathname);

/* daos handle hash table */
struct daos_hhash_table {
	struct d_hhash  *dht_hhash;
};

extern struct daos_hhash_table daos_ht;

/* daos handle hash table helpers */
int daos_hhash_init_feats(uint32_t feats);
static inline int
daos_hhash_init(void)
{
	return daos_hhash_init_feats(D_HASH_FT_GLOCK | D_HASH_FT_LRU);
}
int daos_hhash_fini(void);
struct d_hlink *daos_hhash_link_lookup(uint64_t key);
void daos_hhash_link_insert(struct d_hlink *hlink, int type);
void daos_hhash_link_getref(struct d_hlink *hlink);
void daos_hhash_link_putref(struct d_hlink *hlink);
bool daos_hhash_link_delete(struct d_hlink *hlink);
#define daos_hhash_hlink_init(hlink, ops)	d_hhash_hlink_init(hlink, ops)
#define daos_hhash_link_empty(hlink)		d_hhash_link_empty(hlink)
#define daos_hhash_link_key(hlink, key)		d_hhash_link_key(hlink, key)

typedef int (*daos_hhash_traverse_cb_t)(struct d_hlink *link, void *arg);
int
daos_hhash_traverse(int type, daos_hhash_traverse_cb_t cb, void *arg);

/* daos_recx_t overlap detector */
#define DAOS_RECX_OVERLAP(recx_1, recx_2)				\
	(((recx_1).rx_idx < (recx_2).rx_idx + (recx_2).rx_nr) &&	\
	 ((recx_2).rx_idx < (recx_1).rx_idx + (recx_1).rx_nr))
#define DAOS_RECX_PTR_OVERLAP(recx_1, recx_2)				\
	(((recx_1)->rx_idx < (recx_2)->rx_idx + (recx_2)->rx_nr) &&	\
	 ((recx_2)->rx_idx < (recx_1)->rx_idx + (recx_1)->rx_nr))

#define DAOS_RECX_ADJACENT(recx_1, recx_2)				\
	(((recx_1).rx_idx == (recx_2).rx_idx + (recx_2).rx_nr) ||	\
	 ((recx_2).rx_idx == (recx_1).rx_idx + (recx_1).rx_nr))
#define DAOS_RECX_PTR_ADJACENT(recx_1, recx_2)				\
	(((recx_1)->rx_idx == (recx_2)->rx_idx + (recx_2)->rx_nr) ||	\
	 ((recx_2)->rx_idx == (recx_1)->rx_idx + (recx_1)->rx_nr))

#define DAOS_RECX_END(recx)	((recx).rx_idx + (recx).rx_nr)
#define DAOS_RECX_PTR_END(recx)	((recx)->rx_idx + (recx)->rx_nr)

/** check if recx_1 is covered by recx_2 */
#define DAOS_RECX_COVERED(recx_1, recx_2)				\
	(((recx_1).rx_idx >= (recx_2).rx_idx) &&			\
	 (DAOS_RECX_END(recx_1) <= DAOS_RECX_END(recx_2)))

/**
 * Merge \a src recx to \a dst recx.
 */
static inline void
daos_recx_merge_with_offset_size(daos_recx_t *dst, uint64_t offset, uint64_t size)
{
	uint64_t end;

	end = max(offset + size, DAOS_RECX_PTR_END(dst));
	dst->rx_idx = min(offset, dst->rx_idx);
	dst->rx_nr = end - dst->rx_idx;
}

static inline void
daos_recx_merge(daos_recx_t *src, daos_recx_t *dst)
{
	daos_recx_merge_with_offset_size(dst, src->rx_idx, src->rx_nr);
}

static inline bool
daos_recx_can_merge_with_offset_size(daos_recx_t *recx, uint64_t offset, uint64_t size)
{
	return max(recx->rx_idx, offset) <= min(DAOS_RECX_END(*recx), offset + size);
}

static inline bool
daos_recx_can_merge(daos_recx_t *src, daos_recx_t *dst)
{
	return daos_recx_can_merge_with_offset_size(dst, src->rx_idx, src->rx_nr);
}

/* NVMe shared constants */
#define DAOS_NVME_NUMANODE_NONE		-1
#define DAOS_NVME_MEM_PRIMARY		0

/** Size of (un)expected Mercury buffers */
#define DAOS_RPC_SIZE  (20480) /* 20KiB */
/**
 * Threshold for inline vs bulk transfer
 * If the data size is smaller or equal to this limit, it will be transferred
 * inline in the request/reply. Otherwise, a RDMA transfer will be used.
 * Based on RPC size above and reserve 1KiB for RPC fields and cart/HG headers.
 */
#define DAOS_BULK_LIMIT	(DAOS_RPC_SIZE - 1024) /* Reserve 1KiB for headers */

/* clang-format off */
crt_init_options_t *daos_crt_init_opt_get(bool server, int crt_nr);

int crt_proc_struct_dtx_id(crt_proc_t proc, crt_proc_op_t proc_op,
			   struct dtx_id *dti);
int crt_proc_daos_obj_id_t(crt_proc_t proc, crt_proc_op_t proc_op, daos_obj_id_t *oid);
int crt_proc_daos_prop_t(crt_proc_t proc, crt_proc_op_t proc_op,
			 daos_prop_t **data);
int crt_proc_struct_daos_acl(crt_proc_t proc, crt_proc_op_t proc_op,
			     struct daos_acl **data);
int crt_proc_d_sg_list_t(crt_proc_t proc, crt_proc_op_t proc_op, d_sg_list_t *p);

bool daos_prop_valid(daos_prop_t *prop, bool pool, bool input);
daos_prop_t *daos_prop_dup(daos_prop_t *prop, bool pool, bool input);
int daos_prop_copy(daos_prop_t *prop_req, daos_prop_t *prop_reply);
void daos_prop_fini(daos_prop_t *prop);

int daos_prop_entry_copy(struct daos_prop_entry *entry,
			 struct daos_prop_entry *entry_dup);
daos_recx_t *daos_recx_alloc(uint32_t nr);
void daos_recx_free(daos_recx_t *recx);

void
daos_get_client_uuid(uuid_t *uuidp);
/* clang-format on */

static inline void
daos_parse_ctype(const char *string, daos_cont_layout_t *type)
{
	if (strcasecmp(string, "HDF5") == 0)
		*type = DAOS_PROP_CO_LAYOUT_HDF5;
	else if (strcasecmp(string, "POSIX") == 0)
		*type = DAOS_PROP_CO_LAYOUT_POSIX;
	else if (strcasecmp(string, "PYTHON") == 0)
		*type = DAOS_PROP_CO_LAYOUT_PYTHON;
	else if (strcasecmp(string, "SPARK") == 0)
		*type = DAOS_PROP_CO_LAYOUT_SPARK;
	else if (strcasecmp(string, "DATABASE") == 0 ||
		 strcasecmp(string, "DB") == 0)
		*type = DAOS_PROP_CO_LAYOUT_DATABASE;
	else if (strcasecmp(string, "ROOT") == 0 ||
		 strcasecmp(string, "RNTuple") == 0)
		*type = DAOS_PROP_CO_LAYOUT_ROOT;
	else if (strcasecmp(string, "SEISMIC") == 0 ||
		 strcasecmp(string, "DSG") == 0)
		*type = DAOS_PROP_CO_LAYOUT_SEISMIC;
	else if (strcasecmp(string, "METEO") == 0 ||
		 strcasecmp(string, "FDB") == 0)
		*type = DAOS_PROP_CO_LAYOUT_METEO;
	else
		*type = DAOS_PROP_CO_LAYOUT_UNKNOWN;
}

static inline void
daos_unparse_ctype(daos_cont_layout_t ctype, char *string)
{
	switch (ctype) {
	case DAOS_PROP_CO_LAYOUT_POSIX:
		strcpy(string, "POSIX");
		break;
	case DAOS_PROP_CO_LAYOUT_HDF5:
		strcpy(string, "HDF5");
		break;
	case DAOS_PROP_CO_LAYOUT_PYTHON:
		strcpy(string, "PYTHON");
		break;
	case DAOS_PROP_CO_LAYOUT_SPARK:
		strcpy(string, "SPARK");
		break;
	case DAOS_PROP_CO_LAYOUT_DATABASE:
		strcpy(string, "DATABASE");
		break;
	case DAOS_PROP_CO_LAYOUT_ROOT:
		strcpy(string, "ROOT");
		break;
	case DAOS_PROP_CO_LAYOUT_SEISMIC:
		strcpy(string, "SEISMIC");
		break;
	case DAOS_PROP_CO_LAYOUT_METEO:
		strcpy(string, "METEO");
		break;
	default:
		strcpy(string, "unknown");
		break;
	}
}

static inline void
daos_anchor_set_flags(daos_anchor_t *anchor, uint32_t flags)
{
	anchor->da_flags = flags;
}

static inline uint32_t
daos_anchor_get_flags(daos_anchor_t *anchor)
{
	return anchor->da_flags;
}

static inline void
daos_anchor_set_eof(daos_anchor_t *anchor)
{
	anchor->da_type = DAOS_ANCHOR_TYPE_EOF;
}

static inline void
daos_anchor_set_zero(daos_anchor_t *anchor)
{
	anchor->da_type = DAOS_ANCHOR_TYPE_ZERO;
}

static inline bool
daos_anchor_is_zero(daos_anchor_t *anchor)
{
	return anchor->da_type == DAOS_ANCHOR_TYPE_ZERO;
}

/* default debug log file */
#define DAOS_LOG_DEFAULT	"/tmp/daos.log"

#ifdef NEED_EXPLICIT_BZERO
/* Secure memory scrub */
static inline void
explicit_bzero(void *s, size_t count) {
	memset(s, 0, count);
	asm volatile("" :  : "r"(s) : "memory");
}
#endif /* NEED_EXPLICIT_BZERO */

#endif /* __DAOS_COMMON_H__ */

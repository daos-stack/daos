//
// (C) Copyright 2022-2024 Intel Corporation.
// (C) Copyright 2025-2027 Hewlett Packard Enterprise Development LP.
// (C) Copyright 2025 Vdura Inc.
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"math"
	"runtime"
	"unsafe"

	"github.com/daos-stack/daos/src/control/lib/daos"
)

/*
 #cgo CFLAGS: -I${SRCDIR}/../../../utils/ddb/

 #include <ddb.h>
 #include <daos_errno.h>
*/
import "C"

func daosError(rc C.int) error {
	if rc != 0 {
		return daos.Status(rc)
	}
	return nil
}

func freeString(s *C.char) {
	C.free(unsafe.Pointer(s))
}

// DdbContext wraps the C ddb_ctx structure and provides Go methods for all ddb operations.
type DdbContext struct {
	ctx C.struct_ddb_ctx
}

// Init initializes the ddb context and returns a cleanup function that must be
// called when done.
func (ctx *DdbContext) Init() (func(), error) {
	// Must lock to OS thread because vos init/fini uses ABT init and finalize which must be called on the same thread
	runtime.LockOSThread()

	if err := daosError(ddb_init()); err != nil {
		runtime.UnlockOSThread()
		return nil, err
	}

	ddb_ctx_init(&ctx.ctx) // Initialize with ctx default values

	return func() {
		ddb_fini()
		runtime.UnlockOSThread()
	}, nil
}

// PoolIsOpen reports whether a VOS pool is currently open in the context.
func (ctx *DdbContext) PoolIsOpen() bool {
	return bool(ddb_pool_is_open(&ctx.ctx))
}

// Ls lists the contents at the given VOS tree path.
// When recursive is true, subdirectories are traversed.
// When details is true, additional metadata is printed for each entry.
func (ctx *DdbContext) Ls(path string, recursive bool, details bool) error {
	/* Set up the options */
	options := C.struct_ls_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.recursive = C.bool(recursive)
	options.details = C.bool(details)
	/* Run the c code command */
	return daosError(ddb_run_ls(&ctx.ctx, &options))
}

// Open opens the VOS pool file at path using the DAOS management database at dbPath.
// When writeMode is true, the pool is opened for writing.
func (ctx *DdbContext) Open(path string, dbPath string, writeMode bool) error {
	/* Set up the options */
	options := C.struct_open_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	options.write_mode = C.bool(writeMode)
	/* Run the c code command */
	return daosError(ddb_run_open(&ctx.ctx, &options))
}

// Version prints the ddb tool version information.
func (ctx *DdbContext) Version() error {
	/* Run the c code command */
	return daosError(ddb_run_version(&ctx.ctx))
}

// Close closes the currently opened VOS pool.
func (ctx *DdbContext) Close() error {
	/* Run the c code command */
	return daosError(ddb_run_close(&ctx.ctx))
}

// SuperblockDump prints the VOS pool superblock information.
func (ctx *DdbContext) SuperblockDump() error {
	/* Run the c code command */
	return daosError(ddb_run_superblock_dump(&ctx.ctx))
}

// ValueDump dumps the value at the given VOS tree path.
// If dst is non-empty, the value is written to that file instead of stdout.
func (ctx *DdbContext) ValueDump(path string, dst string) error {
	/* Set up the options */
	options := C.struct_value_dump_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.dst = C.CString(dst)
	defer freeString(options.dst)
	/* Run the c code command */
	return daosError(ddb_run_value_dump(&ctx.ctx, &options))
}

// Rm removes the VOS tree node at the given path.
func (ctx *DdbContext) Rm(path string) error {
	/* Set up the options */
	options := C.struct_rm_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	/* Run the c code command */
	return daosError(ddb_run_rm(&ctx.ctx, &options))
}

// ValueLoad loads a value from the file at src into the VOS tree at dst.
func (ctx *DdbContext) ValueLoad(src string, dst string) error {
	/* Set up the options */
	options := C.struct_value_load_options{}
	options.src = C.CString(src)
	defer freeString(options.src)
	options.dst = C.CString(dst)
	defer freeString(options.dst)
	/* Run the c code command */
	return daosError(ddb_run_value_load(&ctx.ctx, &options))
}

// IlogDump prints the incarnation log entries at the given VOS tree path.
func (ctx *DdbContext) IlogDump(path string) error {
	/* Set up the options */
	options := C.struct_ilog_dump_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	/* Run the c code command */
	return daosError(ddb_run_ilog_dump(&ctx.ctx, &options))
}

// IlogCommit commits the pending incarnation log entries at the given VOS tree path.
func (ctx *DdbContext) IlogCommit(path string) error {
	/* Set up the options */
	options := C.struct_ilog_commit_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	/* Run the c code command */
	return daosError(ddb_run_ilog_commit(&ctx.ctx, &options))
}

// IlogClear clears the incarnation log entries at the given VOS tree path.
func (ctx *DdbContext) IlogClear(path string) error {
	/* Set up the options */
	options := C.struct_ilog_clear_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	/* Run the c code command */
	return daosError(ddb_run_ilog_clear(&ctx.ctx, &options))
}

// DtxDump prints DTX records at the given VOS tree path.
// Pass active or committed to filter the output to the respective DTX table.
func (ctx *DdbContext) DtxDump(path string, active bool, committed bool) error {
	/* Set up the options */
	options := C.struct_dtx_dump_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.active = C.bool(active)
	options.committed = C.bool(committed)
	/* Run the c code command */
	return daosError(ddb_run_dtx_dump(&ctx.ctx, &options))
}

// DtxCmtClear clears committed DTX entries at the given VOS tree path.
func (ctx *DdbContext) DtxCmtClear(path string) error {
	/* Set up the options */
	options := C.struct_dtx_cmt_clear_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	/* Run the c code command */
	return daosError(ddb_run_dtx_cmt_clear(&ctx.ctx, &options))
}

// SmdSync synchronizes the SMD database with the NVMe configuration in nvmeConf,
// using the DAOS management database at dbPath.
func (ctx *DdbContext) SmdSync(nvmeConf string, dbPath string) error {
	/* Set up the options */
	options := C.struct_smd_sync_options{}
	options.nvme_conf = C.CString(nvmeConf)
	defer freeString(options.nvme_conf)
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	/* Run the c code command */
	return daosError(ddb_run_smd_sync(&ctx.ctx, &options))
}

// VeaDump prints the VEA (Versioned Extent Allocator) free-extent information.
func (ctx *DdbContext) VeaDump() error {
	/* Run the c code command */
	return daosError(ddb_run_vea_dump(&ctx.ctx))
}

// VeaUpdate updates the VEA free-extent entry at the given offset with blkCnt blocks.
func (ctx *DdbContext) VeaUpdate(offset string, blkCnt string) error {
	/* Set up the options */
	options := C.struct_vea_update_options{}
	options.offset = C.CString(offset)
	defer freeString(options.offset)
	options.blk_cnt = C.CString(blkCnt)
	defer freeString(options.blk_cnt)
	/* Run the c code command */
	return daosError(ddb_run_vea_update(&ctx.ctx, &options))
}

// DtxActCommit force-commits the active DTX entry identified by dtxID at the given path.
func (ctx *DdbContext) DtxActCommit(path string, dtxID string) error {
	/* Set up the options */
	options := C.struct_dtx_act_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.dtx_id = C.CString(dtxID)
	defer freeString(options.dtx_id)
	/* Run the c code command */
	return daosError(ddb_run_dtx_act_commit(&ctx.ctx, &options))
}

// DtxActAbort force-aborts the active DTX entry identified by dtxID at the given path.
func (ctx *DdbContext) DtxActAbort(path string, dtxID string) error {
	/* Set up the options */
	options := C.struct_dtx_act_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.dtx_id = C.CString(dtxID)
	defer freeString(options.dtx_id)
	/* Run the c code command */
	return daosError(ddb_run_dtx_act_abort(&ctx.ctx, &options))
}

// Feature manages VOS pool compat and incompat feature flags at the given path.
// Pass enable or disable to set or clear the named flags; pass show to list current flags.
func (ctx *DdbContext) Feature(path, dbPath, enable, disable string, show bool) error {
	/* Set up the options */
	options := C.struct_feature_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	if enable != "" {
		cEnable := C.CString(enable)
		defer freeString(cEnable)
		err := daosError(ddb_feature_string2flags(&ctx.ctx, cEnable,
			&options.set_compat_flags, &options.set_incompat_flags))
		if err != nil {
			return err
		}
	}
	if disable != "" {
		cDisable := C.CString(disable)
		defer freeString(cDisable)
		err := daosError(ddb_feature_string2flags(&ctx.ctx, cDisable,
			&options.clear_compat_flags, &options.clear_incompat_flags))
		if err != nil {
			return err
		}
	}
	options.show_features = C.bool(show)
	/* Run the c code command */
	return daosError(ddb_run_feature(&ctx.ctx, &options))
}

// RmPool removes the VOS pool file at path, using the DAOS management database at dbPath.
func (ctx *DdbContext) RmPool(path string, dbPath string) error {
	/* Set up the options */
	options := C.struct_rm_pool_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	/* Run the c code command */
	return daosError(ddb_run_rm_pool(&ctx.ctx, &options))
}

// DtxActDiscardInvalid discards the invalid active DTX entry identified by dtxID at the given path.
func (ctx *DdbContext) DtxActDiscardInvalid(path string, dtxID string) error {
	/* Set up the options */
	options := C.struct_dtx_act_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.dtx_id = C.CString(dtxID)
	defer freeString(options.dtx_id)
	/* Run the c code command */
	return daosError(ddb_run_dtx_act_discard_invalid(&ctx.ctx, &options))
}

// DevList lists the SMD devices recorded in the DAOS management database at dbPath.
func (ctx *DdbContext) DevList(dbPath string) error {
	/* Set up the options */
	options := C.struct_dev_list_options{}
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	/* Run the c code command */
	return daosError(ddb_run_dev_list(&ctx.ctx, &options))
}

// DevReplace replaces the device with oldDevID by newDevID in the SMD database at dbPath.
func (ctx *DdbContext) DevReplace(dbPath string, oldDevID string, newDevID string) error {
	/* Set up the options */
	options := C.struct_dev_replace_options{}
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	options.old_devid = C.CString(oldDevID)
	defer freeString(options.old_devid)
	options.new_devid = C.CString(newDevID)
	defer freeString(options.new_devid)
	/* Run the c code command */
	return daosError(ddb_run_dev_replace(&ctx.ctx, &options))
}

// DtxStat prints DTX statistics at the given VOS tree path.
// When details is true, per-entry statistics are also printed.
func (ctx *DdbContext) DtxStat(path string, details bool) error {
	/* Set up the options */
	options := C.struct_dtx_stat_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.details = C.bool(details)
	/* Run the c code command */
	return daosError(ddb_run_dtx_stat(&ctx.ctx, &options))
}

// ProvMem provisions MD-on-SSD memory for the pool at dbPath.
// It mounts a tmpfs at tmpfsMount with size tmpfsMountSize bytes.
func (ctx *DdbContext) ProvMem(dbPath string, tmpfsMount string, tmpfsMountSize uint) error {
	/* Set up the options */
	options := C.struct_prov_mem_options{}
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	options.tmpfs_mount = C.CString(tmpfsMount)
	defer freeString(options.tmpfs_mount)

	options.tmpfs_mount_size = C.uint(tmpfsMountSize)
	/* Run the c code command */
	return daosError(ddb_run_prov_mem(&ctx.ctx, &options))
}

// DtxAggr runs DTX aggregation on the VOS tree at path.
// Exactly one of cmtTime (a POSIX timestamp) or cmtDate (a date string) must be specified;
// aggregation discards DTX entries committed before that point in time.
func (ctx *DdbContext) DtxAggr(path string, cmtTime uint64, cmtDate string) error {
	/* Set up the options */
	options := C.struct_dtx_aggr_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	if cmtTime != math.MaxUint64 {
		options.format = C.DDB_DTX_AGGR_CMT_TIME
		options.cmt_time = C.uint64_t(cmtTime)
	}
	if cmtDate != "" {
		options.format = C.DDB_DTX_AGGR_CMT_DATE
		options.cmt_date = C.CString(cmtDate)
		defer freeString(options.cmt_date)
	}
	/* Run the c code command */
	return daosError(ddb_run_dtx_aggr(&ctx.ctx, &options))
}

// CsumDump dumps the visible checksum(s) at the VOS tree path to the screen, or to the
// file at dst if provided. epoch selects which version to dump: for a single value akey
// it is the epoch at or before which the value is fetched, and for an array akey it is the
// maximal epoch of the visible record extent(s) to select. Pass math.MaxUint64 (EPOCH_MAX)
// to select the latest.
func (ctx *DdbContext) CsumDump(path string, dst string, epoch uint64) error {
	/* Set up the options */
	options := C.struct_csum_dump_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	if dst != "" {
		options.dst = C.CString(dst)
		defer freeString(options.dst)
	}
	options.epoch = C.uint64_t(epoch)
	/* Run the c code command */
	return daosError(ddb_run_csum_dump(&ctx.ctx, &options))
}

// CsumCheck recomputes the checksum(s) of the value at the VOS tree path and compares them with
// the stored ones. It returns daos.ChecksumError if a mismatch is detected.
//   - path: complete VOS path of the value, including the akey and, for an array value, the extent.
//   - epoch: version to check, as for CsumDump; math.MaxUint64 (EPOCH_MAX) selects the latest.
//   - verbose: print every entry; by default only the corrupted ones are printed.
func (ctx *DdbContext) CsumCheck(path string, epoch uint64, verbose bool) error {
	/* Set up the options */
	options := C.struct_csum_check_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.epoch = C.uint64_t(epoch)
	options.verbose = C.bool(verbose)
	/* Run the c code command */
	return daosError(ddb_run_csum_check(&ctx.ctx, &options))
}

// WalIsOpen reports whether a WAL session is currently open in the context.
func (ctx *DdbContext) WalIsOpen() bool {
	return bool(ddb_wal_is_open(&ctx.ctx))
}

// WalOpen opens the meta and WAL blobs of the MD-on-SSD VOS target at path using the DAOS
// management database at dbPath, without opening the VOS pool and therefore without replaying
// the WAL. When writeMode is true, the session allows modifying commands.
func (ctx *DdbContext) WalOpen(path string, dbPath string, writeMode bool) error {
	options := C.struct_wal_open_options{}
	options.path = C.CString(path)
	defer freeString(options.path)
	options.db_path = C.CString(dbPath)
	defer freeString(options.db_path)
	options.write_mode = C.bool(writeMode)
	return daosError(ddb_run_wal_open(&ctx.ctx, &options))
}

// WalClose closes the currently opened WAL session.
func (ctx *DdbContext) WalClose() error {
	return daosError(ddb_run_wal_close(&ctx.ctx))
}

// WalDumpHdr prints the header of the WAL opened by the current WAL session.
func (ctx *DdbContext) WalDumpHdr() error {
	return daosError(ddb_run_wal_dump_hdr(&ctx.ctx))
}

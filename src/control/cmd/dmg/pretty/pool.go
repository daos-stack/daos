//
// (C) Copyright 2020-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package pretty

import (
	"fmt"
	"io"

	"github.com/dustin/go-humanize"
	"github.com/dustin/go-humanize/english"
	"github.com/pkg/errors"

	pretty "github.com/daos-stack/daos/src/control/cmd/daos/pretty"
	"github.com/daos-stack/daos/src/control/common"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/lib/txtfmt"
)

const msgNoPools = "No pools in system"

// PrintPoolQueryResponse generates a human-readable representation of the supplied
// PoolQueryResp struct and writes it to the supplied io.Writer.
func PrintPoolQueryResponse(pqr *control.PoolQueryResp, out io.Writer, opts ...PrintConfigOption) error {
	if err := pretty.PrintPoolInfo(&pqr.PoolInfo, out); err != nil {
		return err
	}
	pretty.PrintPoolSelfHealDisable(pqr.PoolInfo.SelfHealPolicy, pqr.SysSelfHealPolicy, out)

	return nil
}

// PrintPoolQueryTargetResponse generates a human-readable representation of the supplied
// PoolQueryTargetResp struct and writes it to the supplied io.Writer.
func PrintPoolQueryTargetResponse(pqtr *control.PoolQueryTargetResp, out io.Writer, opts ...PrintConfigOption) error {
	if pqtr == nil {
		return errors.Errorf("nil %T", pqtr)
	}

	for _, info := range pqtr.Infos {
		if err := pretty.PrintPoolQueryTargetInfo(info, out); err != nil {
			return err
		}
	}

	return nil
}

// PrintTierRatio generates a human-readable representation of the supplied
// tier ratio.
func PrintTierRatio(ratio float64) string {
	return fmt.Sprintf("%.2f%%", ratio*100)
}

func printTierBytesRow(fmtName string, tierBytes uint64, numRanks int) txtfmt.TableRow {
	return txtfmt.TableRow{
		fmtName: fmt.Sprintf("%s (%s / rank)",
			humanize.Bytes(tierBytes*uint64(numRanks)),
			humanize.Bytes(tierBytes)),
	}
}

func getPoolCreateRespRows(tierBytes []uint64, tierRatios []float64, numRanks int) (title string, rows []txtfmt.TableRow) {
	title = "Pool created with "
	tierName := "SCM"

	for tierIdx, tierRatio := range tierRatios {
		if tierIdx > 0 {
			title += ","
			tierName = "NVMe"
		}

		title += PrintTierRatio(tierRatio)
		fmtName := fmt.Sprintf("Storage tier %d (%s)", tierIdx, tierName)
		rows = append(rows, printTierBytesRow(fmtName, tierBytes[tierIdx], numRanks))
	}
	title += " storage tier ratio"

	return
}

func getPoolCreateRespRowsMdOnSsd(tierBytes []uint64, tierRatios []float64, numRanks int, memFileBytes uint64) (title string, rows []txtfmt.TableRow) {
	title = "Pool created with "
	tierName := "Metadata"

	for tierIdx, tierRatio := range tierRatios {
		if tierIdx > 0 {
			title += ","
			tierName = "Data"
		}

		title += PrintTierRatio(tierRatio)
		fmtName := tierName + " Storage"
		rows = append(rows, printTierBytesRow(fmtName, tierBytes[tierIdx], numRanks))
	}
	title += " storage tier ratio"

	// Print memory-file size for MD-on-SSD.
	rows = append(rows, printTierBytesRow("Memory File Size", memFileBytes, numRanks))

	return
}

// PrintPoolCreateResponse generates a human-readable representation of the pool create
// response and prints it to the supplied io.Writer.
func PrintPoolCreateResponse(pcr *control.PoolCreateResp, out io.Writer, opts ...PrintConfigOption) error {
	if pcr == nil {
		return errors.New("nil response")
	}

	if len(pcr.TierBytes) == 0 {
		return errors.New("create response had 0 storage tiers")
	}

	var totalSize uint64
	for _, tierBytes := range pcr.TierBytes {
		totalSize += tierBytes
	}

	tierRatios := make([]float64, len(pcr.TierBytes))
	if totalSize != 0 {
		for tierIdx, tierBytes := range pcr.TierBytes {
			tierRatios[tierIdx] = float64(tierBytes) / float64(totalSize)
		}
	}

	if len(pcr.TgtRanks) == 0 {
		return errors.New("create response had 0 target ranks")
	}

	numRanks := len(pcr.TgtRanks)
	fmtArgs := make([]txtfmt.TableRow, 0, 6)
	fmtArgs = append(fmtArgs, txtfmt.TableRow{"UUID": pcr.UUID})
	fmtArgs = append(fmtArgs, txtfmt.TableRow{"Service Leader": fmt.Sprintf("%d", pcr.Leader)})
	fmtArgs = append(fmtArgs, txtfmt.TableRow{"Service Ranks": pretty.PrintRanks(pcr.SvcReps)})
	fmtArgs = append(fmtArgs, txtfmt.TableRow{"Storage Ranks": pretty.PrintRanks(pcr.TgtRanks)})
	fmtArgs = append(fmtArgs, txtfmt.TableRow{
		"Total Size": humanize.Bytes(totalSize * uint64(numRanks)),
	})

	var title string
	var tierRows []txtfmt.TableRow
	if pcr.MdOnSsdActive {
		title, tierRows = getPoolCreateRespRowsMdOnSsd(pcr.TierBytes, tierRatios, numRanks,
			pcr.MemFileBytes)
	} else {
		title, tierRows = getPoolCreateRespRows(pcr.TierBytes, tierRatios, numRanks)
	}
	fmtArgs = append(fmtArgs, tierRows...)

	_, err := fmt.Fprintln(out, txtfmt.FormatEntity(title, fmtArgs))
	return err
}

// PrintListPoolsResponse generates a human-readable representation of the
// supplied ListPoolsResp struct and writes it to the supplied io.Writer.
// Additional columns for pool UUID and service replicas if verbose is set.
func PrintListPoolsResponse(out, outErr io.Writer, resp *control.ListPoolsResp, verbose bool, noQuery bool) error {
	warn, err := resp.Validate()
	if err != nil {
		return err
	}
	if warn != "" {
		fmt.Fprintln(outErr, warn)
	}

	// Filter out any pools that had query errors.
	queriedPools := make([]*daos.PoolInfo, 0, len(resp.Pools))
	for _, pool := range resp.Pools {
		if _, found := resp.QueryErrors[pool.UUID]; found {
			continue
		}
		queriedPools = append(queriedPools, pool)
	}

	return pretty.PrintPoolList(queriedPools, out, verbose)
}

// PrintPoolProperties displays a two-column table of pool property names and values.
func PrintPoolProperties(poolID string, out io.Writer, properties ...*daos.PoolProperty) {
	fmt.Fprintf(out, "Pool %s properties:\n", poolID)

	nameTitle := "Name"
	valueTitle := "Value"
	table := []txtfmt.TableRow{}
	for _, prop := range properties {
		if prop == nil {
			continue
		}
		row := txtfmt.TableRow{}
		row[nameTitle] = fmt.Sprintf("%s (%s)", prop.Description, prop.Name)
		row[valueTitle] = prop.StringValue()
		table = append(table, row)
	}

	tf := txtfmt.NewTableFormatter(nameTitle, valueTitle)
	tf.InitWriter(out)
	tf.Format(table)
}

// poolReintModeText describes how a rank was reintegrated, or returns an empty string if that
// was not reported. The reason is added when it explains why the mode is not incremental.
func poolReintModeText(ri *control.PoolReintRankInfo) string {
	var mode string
	switch ri.Mode {
	case control.PoolReintModeUnknown:
		return ""
	case control.PoolReintModeIncremental:
		mode = "incremental"
	case control.PoolReintModeIncrPartialFull:
		mode = "incremental, partial full"
	case control.PoolReintModeFull:
		mode = "full"
	case control.PoolReintModeNotApplicable:
		mode = "not applicable"
	case control.PoolReintModeSkipped:
		mode = "skipped"
	default:
		// Not known to this version: shown by its number rather than dropped.
		mode = fmt.Sprintf("mode %s", ri.Mode)
	}

	var reason string
	switch ri.Reason {
	case control.PoolReintReasonNone, control.PoolReintReasonSatisfied:
		return mode
	case control.PoolReintReasonNoWindow:
		reason = "no incremental window"
	case control.PoolReintReasonNotTopWindow:
		reason = "not all members of the latest incremental window"
	case control.PoolReintReasonAlignedNotAll:
		reason = "not all incremental windows or baseline not healthy"
	case control.PoolReintReasonNotAligned:
		reason = "not aligned with the incremental windows"
	case control.PoolReintReasonRecordUnreadable:
		reason = "incremental window record unreadable"
	case control.PoolReintReasonPoolConfig:
		reason = "pool configuration not supported"
	case control.PoolReintReasonPoolNotEnabled:
		reason = "pool not enabled for incremental reintegration (created by an earlier version)"
	case control.PoolReintReasonOwesFull:
		reason = "the targets owe a full reintegration"
	case control.PoolReintReasonContSnapshot:
		reason = "container with snapshots"
	default:
		reason = fmt.Sprintf("reason %s", ri.Reason)
	}

	return fmt.Sprintf("%s (%s)", mode, reason)
}

// poolReintNote returns what is to be told about a reintegrate response as a whole, if
// anything: none for the other operations and for an engine that reports nothing.
func poolReintNote(resp *control.PoolRanksResp) string {
	if resp.Preparing {
		// It is the state which tells it; there may be no rank to name.
		notReady := "The pool cannot start it yet, it may be waiting for an earlier " +
			"rebuild to be taken over."
		if len(resp.PreparingRanks) > 0 {
			rs := ranklist.RankSetFromRanks(resp.PreparingRanks)
			notReady = fmt.Sprintf("%s %s not ready yet.",
				english.PluralWord(rs.Count(), "Rank", "Ranks"), rs.RangedString())
		}
		// Not committed doesn't mean no side effect: the ranks may have started to
		// reset or discard their data already.
		return fmt.Sprintf("Pool %s: reintegration is still being prepared. No pool map "+
			"update was committed by this request. Data preparation may already be "+
			"in progress. %s Run the same command again later.", resp.ID, notReady)
	}

	if len(resp.RankInfo) > 0 {
		skipped := 0
		for _, ri := range resp.RankInfo {
			if ri.Mode == control.PoolReintModeSkipped {
				skipped++
			}
		}
		if skipped == len(resp.RankInfo) {
			return fmt.Sprintf("Pool %s: nothing to reintegrate, the targets are up "+
				"or up-in already.", resp.ID)
		}
	}

	if resp.Rebuild == control.PoolReintRebuildScheduled {
		// Queued, and delayed for a reintegration: not known to be running.
		return fmt.Sprintf("Pool %s: rebuild scheduled.", resp.ID)
	}

	return ""
}

// PrintPoolRanksResps generates a table showing results of operations on pool ranks. Each row will
// indicate a common result for a group of ranks on a pool. If a reintegration reports how the
// ranks were reintegrated, a column shows it, and what applies to a pool as a whole is told
// after the table.
func PrintPoolRanksResps(out io.Writer, resps ...*control.PoolRanksResp) error {
	if len(resps) == 0 {
		fmt.Fprintln(out, "No pool ranks processed")
		return nil
	}

	// Results are aggregated based on error messages, and on the reintegration mode of the
	// successful ranks if any, for a given pool ID.
	type rowKey struct {
		msg  string
		mode string
	}
	poolRowRanks := make(map[string]map[rowKey][]ranklist.Rank)
	poolPreparing := make(map[string]bool)
	poolIDs := make(common.StringSet)
	errMsgs := make(common.StringSet)
	modes := make(common.StringSet)
	hasModes := false
	var notes []string

	for _, resp := range resps {
		if len(resp.Results) == 0 {
			continue
		}

		id := resp.ID
		poolIDs.Add(id)
		if _, exists := poolRowRanks[id]; exists {
			return errors.Errorf("multiple PoolRanksResps for the same pool %q", id)
		}

		rankModes := make(map[ranklist.Rank]string)
		for _, ri := range resp.RankInfo {
			if ri != nil {
				rankModes[ri.Rank] = poolReintModeText(ri)
			}
		}

		seenRanks := make(map[ranklist.Rank]struct{})
		poolRowRanks[id] = make(map[rowKey][]ranklist.Rank)
		poolPreparing[id] = resp.Preparing

		for _, res := range resp.Results {
			var key rowKey // Zero value used for successful ranks with no mode.
			if res.Errored {
				key.msg = res.Msg
			} else {
				key.mode = rankModes[res.Rank]
			}

			if _, exists := seenRanks[res.Rank]; exists {
				return errors.Errorf("multiple PoolRankResults for rank %d", res.Rank)
			}
			seenRanks[res.Rank] = struct{}{}

			poolRowRanks[id][key] = append(poolRowRanks[id][key], res.Rank)
			errMsgs.Add(key.msg)
			modes.Add(key.mode)
			if key.mode != "" {
				hasModes = true
			}
		}

		if note := poolReintNote(resp); note != "" {
			notes = append(notes, note)
		}
	}

	titles := []string{"Pool", "Ranks", "Result", "Reason"}
	if hasModes {
		titles = append(titles, "Mode")
	}
	formatter := txtfmt.NewTableFormatter(titles...)
	var table []txtfmt.TableRow

	for _, id := range poolIDs.ToSlice() {
		rowRanks := poolRowRanks[id]
		for _, msg := range errMsgs.ToSlice() {
			for _, mode := range modes.ToSlice() {
				ranks, exists := rowRanks[rowKey{msg: msg, mode: mode}]
				if !exists || len(ranks) == 0 {
					continue
				}
				rs := ranklist.RankSetFromRanks(ranks)

				result := "OK"
				reason := "-"
				if msg != "" {
					result = "FAIL"
					if poolPreparing[id] {
						result = "PREPARING"
					}
					reason = msg
				}
				row := txtfmt.TableRow{
					"Pool":   id,
					"Ranks":  rs.String(),
					"Result": result,
					"Reason": reason,
				}
				if hasModes {
					row["Mode"] = "-"
					if mode != "" {
						row["Mode"] = mode
					}
				}
				table = append(table, row)
			}
		}
	}

	fmt.Fprintln(out, formatter.Format(table))
	for _, note := range notes {
		fmt.Fprintln(out, note)
	}
	return nil
}

// PrintPoolDiscardResp writes the per-rank discard submission results.
func PrintPoolDiscardResp(out io.Writer, resp *control.PoolDiscardResp) error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}

	for _, result := range resp.Results {
		if result == nil {
			return errors.New("nil pool discard submission result")
		}
		var outcome string
		switch result.Outcome {
		case control.PoolDiscardOutcomeAccepted:
			outcome = "accepted"
		case control.PoolDiscardOutcomeReused:
			outcome = "reused active manual discard"
		case control.PoolDiscardOutcomeRejected:
			outcome = "rejected"
		case control.PoolDiscardOutcomeNotSent:
			outcome = "not sent"
		case control.PoolDiscardOutcomeUnknown:
			outcome = "acceptance unknown"
		default:
			outcome = fmt.Sprintf("unknown outcome %d", result.Outcome)
		}
		if result.Status != 0 {
			outcome += fmt.Sprintf(": %s", daos.Status(result.Status))
		}
		if _, err := fmt.Fprintf(out, "rank %d: %s\n", result.Rank, outcome); err != nil {
			return err
		}
	}
	_, err := fmt.Fprintln(out, "Submission results describe this attempt, not completion; "+
		"use 'dmg pool query-discard' to inspect history and progress")
	return err
}

// PrintPoolDiscardQueryResp writes the per-rank discard progress or query failures.
func PrintPoolDiscardQueryResp(out io.Writer, resp *control.PoolDiscardQueryResp) error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}

	for _, s := range resp.States {
		if s == nil {
			return errors.New("nil pool discard query state")
		}
		if s.QueryStatus != 0 {
			if _, err := fmt.Fprintf(out, "rank %d: query failed: %s; discard state unknown\n", s.Rank,
				daos.Status(s.QueryStatus)); err != nil {
				return err
			}
			continue
		}

		var status string

		switch s.Phase {
		case control.PoolDiscardNever:
			status = "no discard since engine start"
		case control.PoolDiscardDiscarding:
			status = "discarding"
		case control.PoolDiscardQuiescing:
			status = "quiescing (waiting for NVMe GC)"
		case control.PoolDiscardDone:
			status = fmt.Sprintf("done (%d sec ago)", s.DoneAgeSec)
		case control.PoolDiscardFailed:
			status = fmt.Sprintf("discard failed: %s", daos.Status(s.Status))
		default:
			status = fmt.Sprintf("unknown phase %d", s.Phase)
		}

		source := "unknown"
		versionLabel := "map version"
		switch s.Source {
		case control.PoolDiscardSourceManual:
			source = "manual"
			versionLabel = "leader map version"
		case control.PoolDiscardSourceAutomatic:
			source = "automatic"
			versionLabel = "local map version"
		case control.PoolDiscardSourceUnknown:
		default:
			source = fmt.Sprintf("unknown (%d)", s.Source)
		}
		version := "unknown"
		if s.MapVersion != 0 {
			version = fmt.Sprintf("%d", s.MapVersion)
		}
		if _, err := fmt.Fprintf(out, "rank %d: %s; source %s, %s %s\n", s.Rank,
			status, source, versionLabel, version); err != nil {
			return err
		}
	}
	return nil
}

//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package pretty

import (
	"fmt"
	"io"
	"sort"

	"github.com/dustin/go-humanize"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/lib/txtfmt"
)

func boolStr(b bool) string {
	if b {
		return "yes"
	}
	return "no"
}

func printObjShardBkts(rank *control.ObjBktsRank, tgt *control.ObjBktsTarget, shard *control.ObjShardBkts, out io.Writer) {
	fmt.Fprintf(out, "Rank %d (%s), target %d, shard %d, layout version %d\n", rank.Rank,
		rank.Addr, tgt.TargetIdx, shard.Shard, shard.LayoutVer)

	iw := txtfmt.NewIndentWriter(out)
	fmt.Fprintf(iw, "Durable bucket count: %d\n", shard.BktCnt)
	if shard.Cached {
		fmt.Fprintf(iw, "Cached bucket count: %d\n", shard.CachedBktCnt)
		if shard.Mismatch {
			fmt.Fprintln(iw, "WARNING: cached bucket chain differs from the durable one")
		}
	} else {
		fmt.Fprintln(iw, "Cached: no")
	}

	if len(shard.Bkts) == 0 {
		fmt.Fprintln(out)
		return
	}

	idTitle := "Bucket ID"
	sharedTitle := "Shared"
	allocTitle := "Allocated"
	maxTitle := "Max Size"
	tf := txtfmt.NewTableFormatter(idTitle, sharedTitle, allocTitle, maxTitle)
	tf.InitWriter(iw)

	var table []txtfmt.TableRow
	for _, bkt := range shard.Bkts {
		table = append(table, txtfmt.TableRow{
			idTitle:     fmt.Sprintf("%d", bkt.ID),
			sharedTitle: boolStr(bkt.Shared),
			allocTitle:  humanize.IBytes(bkt.Allocated),
			maxTitle:    humanize.IBytes(bkt.MaxSize),
		})
	}
	tf.Format(table)
	fmt.Fprintln(out)
}

// PrintObjBktsQueryResp generates a human-readable representation of the supplied
// ObjBktsQueryResp and writes it to the supplied io.Writer.
func PrintObjBktsQueryResp(resp *control.ObjBktsQueryResp, out io.Writer) error {
	if resp == nil {
		return errors.Errorf("nil %T", resp)
	}

	found := false
	for _, rank := range resp.Ranks {
		if rank.Status != daos.Success {
			fmt.Fprintf(out, "Rank %d (%s): %s\n", rank.Rank, rank.Addr, rank.Status)
			continue
		}

		// Group the failed targets by status to keep the output short.
		failed := make(map[daos.Status]*ranklist.RankSet)
		for _, tgt := range rank.Targets {
			if tgt.Status != daos.Success {
				if _, ok := failed[tgt.Status]; !ok {
					failed[tgt.Status] = ranklist.NewRankSet()
				}
				failed[tgt.Status].Add(ranklist.Rank(tgt.TargetIdx))
				continue
			}
			for _, shard := range tgt.Shards {
				found = true
				printObjShardBkts(rank, tgt, shard, out)
			}
		}

		statuses := make([]daos.Status, 0, len(failed))
		for st := range failed {
			statuses = append(statuses, st)
		}
		sort.Slice(statuses, func(i, j int) bool { return statuses[i] > statuses[j] })
		for _, st := range statuses {
			fmt.Fprintf(out, "Rank %d (%s), target(s) %s: %s\n", rank.Rank, rank.Addr,
				failed[st].RangedString(), st)
		}
	}

	if !found {
		fmt.Fprintln(out, "No object shard found")
	}

	return nil
}

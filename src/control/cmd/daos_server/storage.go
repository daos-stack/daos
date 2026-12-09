//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"os"
	"path/filepath"

	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common"
	"github.com/daos-stack/daos/src/control/common/cmdutil"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
	"github.com/daos-stack/daos/src/control/server"
	"github.com/daos-stack/daos/src/control/server/engine"
	"github.com/daos-stack/daos/src/control/server/storage"
)

type storageCmd struct {
	PrepareReformat storagePrepareReformatCmd `command:"prepare-reformat" description:"Remove the superblock of a local engine with daos_server stopped, so that the engine requests a format when daos_server is next started"`
}

type storagePrepareReformatCmd struct {
	cfgCmd
	cmdutil.LogCmd
	Rank        *uint32 `short:"r" long:"rank" description:"Rank of the engine to prepare, found by reading the superblocks of the engines in the server config file"`
	EngineIndex *uint32 `short:"e" long:"engine-index" description:"0-based position of the engine in the engines list of the server config file; use instead of --rank when the rank cannot be found"`

	checkDupeProcess func() error
	getConsent       func() bool
	sys              storage.SystemProvider
}

type superblockStatus int

const (
	sbRankSet superblockStatus = iota
	sbRankUnset
	sbMissing
	sbInvalid
	sbUnreadable
	sbInaccessible
)

// engineSlot records what was found on disk for a configured engine.
type engineSlot struct {
	index    uint32
	path     string
	provider *storage.Provider
	instance *server.EngineInstance
	status   superblockStatus
	sb       *server.Superblock
	err      error
}

func (s *engineSlot) rank() ranklist.Rank {
	if s.status != sbRankSet {
		return ranklist.NilRank
	}
	return *s.sb.Rank
}

func (s *engineSlot) result() string {
	switch s.status {
	case sbRankSet:
		return fmt.Sprintf("rank %d, uuid %s", *s.sb.Rank, s.sb.UUID)
	case sbRankUnset:
		return fmt.Sprintf("rank unset, uuid %s", s.sb.UUID)
	case sbMissing:
		return "missing"
	case sbInvalid:
		return s.err.Error()
	case sbUnreadable:
		return fmt.Sprintf("unreadable: %s", s.err)
	default:
		return fmt.Sprintf("storage inaccessible: %s", s.err)
	}
}

func (s *engineSlot) String() string {
	return fmt.Sprintf("engine %d  %s  %s", s.index, s.path, s.result())
}

// fileExists is true unless the file is known to be absent or its storage
// could not be verified.
func (s *engineSlot) fileExists() bool {
	return s.status != sbMissing && s.status != sbInaccessible
}

func (s *engineSlot) sameIdentity(other *engineSlot) bool {
	if s.status != other.status {
		return false
	}
	if s.sb == nil || other.sb == nil {
		return s.sb == other.sb
	}
	return s.sb.UUID == other.sb.UUID && s.rank() == other.rank()
}

func (cmd *storagePrepareReformatCmd) checkSelector() error {
	switch {
	case cmd.Rank != nil && cmd.EngineIndex != nil:
		return errors.New("specify only one of --rank or --engine-index")
	case cmd.Rank == nil && cmd.EngineIndex == nil:
		return errors.New("specify one of --rank or --engine-index")
	case cmd.Rank != nil && ranklist.Rank(*cmd.Rank) > ranklist.MaxRank:
		return errors.Errorf("invalid rank %d", *cmd.Rank)
	}
	return nil
}

func (cmd *storagePrepareReformatCmd) checkStopped() error {
	check := cmd.checkDupeProcess
	if check == nil {
		check = common.CheckDupeProcess
	}
	return errors.Wrap(check(), "stop daos_server before preparing local storage for reformat")
}

func (cmd *storagePrepareReformatCmd) engineSlots() ([]*engineSlot, error) {
	slots := make([]*engineSlot, 0, len(cmd.config.Engines))
	for i, ec := range cmd.config.Engines {
		cfg := ec.WithIndex(uint32(i))
		provider := storage.DefaultProvider(cmd.Logger, i, &cfg.Storage)
		if cmd.sys != nil {
			provider.Sys = cmd.sys
		}
		slot := &engineSlot{
			index:    uint32(i),
			provider: provider,
			instance: server.NewEngineInstance(cmd.Logger, provider, nil,
				engine.NewRunner(cmd.Logger, cfg), nil),
		}
		var err error
		slot.path, err = filepath.Abs(slot.instance.SuperblockPath())
		if err != nil {
			return nil, errors.Wrap(err, "resolving superblock path")
		}
		slots = append(slots, slot)
	}
	return slots, nil
}

// checkStorage verifies that a superblock absent from the engine's metadata
// directory is really absent rather than on storage that is not mounted.
func (cmd *storagePrepareReformatCmd) checkStorage(slot *engineSlot) error {
	if !cmd.config.Metadata.HasPath() || cmd.config.Metadata.DevicePath != "" {
		mounted, err := slot.provider.ControlMetadataIsMounted()
		if err != nil {
			return errors.Wrap(err, "checking metadata mount")
		}
		if !mounted {
			return errors.New("metadata storage is not mounted; mount it before " +
				"preparing it for reformat")
		}
	}

	if _, err := os.Stat(slot.provider.ControlMetadataEnginePath()); err != nil {
		return errors.Wrap(err, "metadata directory")
	}
	return nil
}

// inspect reads the slot's superblock without changing anything on disk.
func (cmd *storagePrepareReformatCmd) inspect(slot *engineSlot) {
	slot.sb, slot.err = nil, nil
	if err := cmd.checkStorage(slot); err != nil {
		slot.status, slot.err = sbInaccessible, err
		return
	}

	sb, err := slot.instance.ReadLocalSuperblock()
	switch {
	case err == nil && sb.ValidRank && sb.Rank != nil:
		slot.status, slot.sb = sbRankSet, sb
	case err == nil:
		slot.status, slot.sb = sbRankUnset, sb
	case os.IsNotExist(errors.Cause(err)):
		slot.status = sbMissing
	case server.IsInvalidSuperblock(err):
		slot.status, slot.err = sbInvalid, err
	default:
		slot.status, slot.err = sbUnreadable, err
	}
}

// findRank selects the only engine whose superblock records the rank. Any
// superblock that cannot be read or trusted could hide another match, so the
// lookup then fails without changing anything.
func (cmd *storagePrepareReformatCmd) findRank(slots []*engineSlot, rank ranklist.Rank) (*engineSlot, error) {
	var matches []*engineSlot
	var unverified, inaccessible, exists, duplicateUUID bool
	seenUUIDs := make(map[uuid.UUID]struct{})
	for _, slot := range slots {
		cmd.inspect(slot)
		if slot.sb != nil {
			// inspect has already validated the UUID.
			id := uuid.MustParse(slot.sb.UUID)
			if _, seen := seenUUIDs[id]; seen {
				duplicateUUID = true
			}
			seenUUIDs[id] = struct{}{}
		}
		switch slot.status {
		case sbRankSet:
			if slot.rank() == rank {
				matches = append(matches, slot)
			}
		case sbInvalid, sbUnreadable:
			unverified = true
		case sbInaccessible:
			unverified, inaccessible = true, true
		}
		exists = exists || slot.fileExists()
	}
	if len(matches) == 1 && !unverified && !duplicateUUID {
		return matches[0], nil
	}

	reason := fmt.Sprintf("rank %d not found", rank)
	switch {
	case len(matches) > 1:
		reason = fmt.Sprintf("rank %d found in %d superblocks", rank, len(matches))
	case unverified:
		reason = "not every configured superblock could be verified"
	case duplicateUUID:
		reason = "multiple configured superblocks have the same UUID"
	}
	cmd.Errorf("Cannot identify rank %d (%s); no files changed.", rank, reason)
	for _, slot := range slots {
		cmd.Info(slot.String())
	}
	if inaccessible {
		cmd.Info("Make the metadata storage of every configured engine accessible, then retry.")
	}
	if exists {
		cmd.Info("Examine the listed superblocks manually and compare their UUIDs with your " +
			"pre-maintenance record.")
	} else if !inaccessible {
		cmd.Info("No superblock exists on the configured storage; nothing to remove.")
	}

	return nil, errors.Errorf("cannot identify rank %d; no files changed", rank)
}

// checkIndex verifies the explicitly selected engine and asks the operator to
// confirm removal of its superblock. A nil slot means there is nothing to remove.
func (cmd *storagePrepareReformatCmd) checkIndex(slots []*engineSlot, idx uint32) (*engineSlot, error) {
	if int(idx) >= len(slots) {
		return nil, errors.Errorf("engine with index %d not found", idx)
	}
	slot := slots[idx]

	cmd.inspect(slot)
	switch slot.status {
	case sbInaccessible:
		return nil, errors.Wrapf(slot.err, "engine %d", idx)
	case sbInvalid, sbUnreadable:
		cmd.Info(slot.String())
		cmd.Info("Examine the superblock manually; no files changed.")
		return nil, errors.Errorf("engine %d superblock cannot be verified", idx)
	case sbMissing:
		cmd.Infof("Engine instance %d has no superblock at %s; nothing to remove.", idx,
			slot.path)
		return nil, nil
	}

	cmd.Infof("Engine instance %d superblock %s: %s", idx, slot.path,
		slot.result())
	cmd.Info("The superblock was selected by engine index and will be removed; the engine " +
		"will request a format when daos_server is next started.")
	cmd.Info("Confirm that this UUID and engine slot match your pre-maintenance record. " +
		"Do not proceed if they conflict or this is a newly created replacement superblock.")
	getConsent := cmd.getConsent
	if getConsent == nil {
		getConsent = func() bool { return common.GetConsent(cmd) }
	}
	if !getConsent() {
		return nil, errNoConsent
	}

	return slot, nil
}

func (cmd *storagePrepareReformatCmd) prepareEngine() error {
	if cmd.config == nil {
		return errors.New("server config is required; --ignore-config is not supported")
	}
	if err := cmd.config.Validate(cmd.Logger); err != nil {
		return err
	}

	slots, err := cmd.engineSlots()
	if err != nil {
		return err
	}
	var slot *engineSlot
	if cmd.Rank != nil {
		slot, err = cmd.findRank(slots, ranklist.Rank(*cmd.Rank))
	} else {
		slot, err = cmd.checkIndex(slots, *cmd.EngineIndex)
	}
	if err != nil || slot == nil {
		return err
	}

	// Recheck the selection immediately before removal.
	selected := *slot
	cmd.inspect(slot)
	if !slot.sameIdentity(&selected) {
		cmd.Info(slot.String())
		return errors.Errorf("engine %d superblock changed during preparation; no files "+
			"changed", slot.index)
	}
	if err := cmd.checkStopped(); err != nil {
		return err
	}

	if err := server.PrepareEngineReformat(slot.instance); err != nil {
		return err
	}

	rankMsg := ""
	if slot.status == sbRankSet {
		rankMsg = fmt.Sprintf(" (rank %d)", slot.rank())
	}
	cmd.Infof("Engine instance %d%s prepared for reformat (superblock %s removed).\n"+
		"Start the instance by starting daos_server; the engine will then wait for "+
		"\"dmg storage format\".", slot.index, rankMsg, slot.path)
	return nil
}

// Execute prepares local engine storage without contacting a running daos_server.
func (cmd *storagePrepareReformatCmd) Execute(_ []string) error {
	if err := cmd.checkSelector(); err != nil {
		return err
	}
	if err := cmd.checkStopped(); err != nil {
		return err
	}

	return cmd.prepareEngine()
}

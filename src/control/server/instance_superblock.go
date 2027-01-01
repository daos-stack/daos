//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package server

import (
	"fmt"
	"os"
	"path/filepath"

	uuid "github.com/google/uuid"
	"github.com/pkg/errors"
	"gopkg.in/yaml.v2"

	"github.com/daos-stack/daos/src/control/common"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/lib/ranklist"
)

const (
	defaultStoragePath = "/mnt/daos"
	defaultGroupName   = "daos_engine"
	superblockVersion  = 1
)

// Superblock is the per-Instance superblock
type Superblock struct {
	Version         uint8
	UUID            string
	System          string
	Rank            *ranklist.Rank
	URI             string
	ValidRank       bool
	HostFaultDomain string
	Incarnation     uint64
}

// TODO: Marshal/Unmarshal using a binary representation?

// Marshal transforms the Superblock into a storable representation
func (sb *Superblock) Marshal() ([]byte, error) {
	data, err := yaml.Marshal(sb)
	if err != nil {
		return nil, errors.Wrapf(err, "Failed to marshal %+v", sb)
	}
	return data, nil
}

// Unmarshal reconstitutes a Superblock from a Marshaled representation
func (sb *Superblock) Unmarshal(raw []byte) error {
	return yaml.Unmarshal(raw, sb)
}

func (ei *EngineInstance) superblockPath() string {
	storagePath := ei.storage.ControlMetadataEnginePath()
	return filepath.Join(ei.fsRoot, storagePath, "superblock")
}

// SuperblockPath returns the location of the engine's superblock file.
func (ei *EngineInstance) SuperblockPath() string {
	return ei.superblockPath()
}

func (ei *EngineInstance) superblockSystemName() string {
	if name := ei.runner.GetConfig().SystemName; name != "" {
		return name
	}
	return defaultGroupName
}

// InvalidSuperblockError indicates that a superblock file exists but its
// contents do not identify an engine in this system.
type InvalidSuperblockError struct {
	Reason string
}

func (e *InvalidSuperblockError) Error() string {
	return "invalid superblock: " + e.Reason
}

// IsInvalidSuperblock returns true if the error is an InvalidSuperblockError.
func IsInvalidSuperblock(err error) bool {
	_, ok := errors.Cause(err).(*InvalidSuperblockError)
	return ok
}

// ReadLocalSuperblock reads and checks the engine's superblock file without
// mounting storage or updating the cached superblock. File access errors are
// returned unchanged; undecodable contents, an invalid UUID or a different
// system name are returned as InvalidSuperblockError.
func (ei *EngineInstance) ReadLocalSuperblock() (*Superblock, error) {
	data, err := ei.storage.Sys.ReadFile(ei.superblockPath())
	if err != nil {
		return nil, err
	}

	sb := &Superblock{}
	if err := sb.Unmarshal(data); err != nil {
		return nil, &InvalidSuperblockError{Reason: err.Error()}
	}
	if id, err := uuid.Parse(sb.UUID); err != nil || id == uuid.Nil {
		return nil, &InvalidSuperblockError{Reason: fmt.Sprintf("uuid %q", sb.UUID)}
	}
	if expSys := ei.superblockSystemName(); sb.System != expSys {
		return nil, &InvalidSuperblockError{
			Reason: fmt.Sprintf("system %q, expected %q", sb.System, expSys),
		}
	}
	if sb.ValidRank && (sb.Rank == nil || *sb.Rank > ranklist.MaxRank) {
		return nil, &InvalidSuperblockError{Reason: "valid rank flag with missing or invalid rank"}
	}

	return sb, nil
}

func (ei *EngineInstance) setSuperblock(sb *Superblock) {
	ei.Lock()
	defer ei.Unlock()
	ei._superblock = sb
}

func (ei *EngineInstance) getSuperblock() *Superblock {
	ei.RLock()
	defer ei.RUnlock()

	if ei._superblock == nil {
		return nil
	}

	// Make a read-only copy to avoid race warnings.
	// NB: There is not currently any logic that relies
	// on the returned Superblock being "live", i.e. the
	// actual in-memory struct. If that changes, then the
	// Superblock struct will probably need some locking to
	// provide thread-safe access to its fields.
	sbCopy := *ei._superblock
	return &sbCopy
}

func (ei *EngineInstance) hasSuperblock() bool {
	return ei.getSuperblock() != nil
}

// needsSuperblock indicates whether or not the instance appears
// to need a superblock to be created in order to start.
//
// Should not be called if SCM format is required.
func (ei *EngineInstance) needsSuperblock() (bool, error) {
	if ei.hasSuperblock() {
		ei.log.Debugf("instance %d already has superblock", ei.Index())
		return false, nil
	}

	err := ei.ReadSuperblock()
	if os.IsNotExist(errors.Cause(err)) {
		ei.log.Debugf("instance %d: superblock not found", ei.Index())
		return true, nil
	}

	if err != nil {
		ei.log.Debugf("instance %d failed to read superblock", ei.Index())
		return true, errors.Wrap(err, "failed to read existing superblock")
	}

	ei.log.Debugf("instance %d: superblock found", ei.Index())
	return false, nil
}

// createSuperblock creates instance superblock if needed.
func (ei *EngineInstance) createSuperblock() error {
	if ei.IsStarted() {
		return errors.Errorf("can't create superblock: instance %d already started", ei.Index())
	}

	needsSuperblock, err := ei.needsSuperblock() // scm format completed by now
	if !needsSuperblock {
		return nil
	}
	if err != nil {
		return err
	}

	if err := ei.MountMetadata(); err != nil {
		return err
	}

	u, err := uuid.NewRandom()
	if err != nil {
		return errors.Wrap(err, "Failed to generate instance UUID")
	}

	superblock := &Superblock{
		Version: superblockVersion,
		UUID:    u.String(),
		System:  ei.superblockSystemName(),
	}

	if ei.hostFaultDomain != nil {
		superblock.HostFaultDomain = ei.hostFaultDomain.String()
	}

	ei.setSuperblock(superblock)
	ei.log.Debugf("index %d: creating %s: (rank: %s, uuid: %s)",
		ei.Index(), ei.superblockPath(), superblock.Rank, superblock.UUID)

	return ei.WriteSuperblock()
}

// WriteSuperblock writes the instance's superblock
// to storage.
func (ei *EngineInstance) WriteSuperblock() error {
	ei.log.Debugf("instance %d: writing superblock at %s", ei.Index(), ei.superblockPath())
	return WriteSuperblock(ei.superblockPath(), ei.getSuperblock())
}

// ReadSuperblock reads the instance's superblock from storage.
func (ei *EngineInstance) ReadSuperblock() error {
	if err := ei.MountMetadata(); err != nil {
		return errors.Wrap(err, "failed to mount control metadata device")
	}

	msgIdx := fmt.Sprintf("instance %d", ei.Index())
	sbPath := ei.superblockPath()
	ei.log.Tracef("%s: read sb: %q", msgIdx, sbPath)

	data, err := ei.storage.Sys.ReadFile(sbPath)
	if err != nil {
		return errors.Wrapf(err, "%s: failed to read Superblock from %s", msgIdx, sbPath)
	}

	sb := &Superblock{}
	if err := sb.Unmarshal(data); err != nil {
		return err
	}

	ei.setSuperblock(sb)

	return nil
}

// RemoveSuperblock removes a superblock from storage.
func (ei *EngineInstance) RemoveSuperblock() error {
	ei.setSuperblock(nil)

	ei.log.Debugf("instance %d: removing superblock at %s", ei.Index(), ei.superblockPath())
	return os.Remove(ei.superblockPath())
}

// PrepareEngineReformat removes a stopped engine's superblock and persists the removal.
// An already-removed superblock is not an error.
func PrepareEngineReformat(eng Engine) error {
	engineIndex := eng.Index()
	if eng.IsStarted() {
		return errors.Errorf("engine %d is still running; stop the engine "+
			"before preparing it for reformat", engineIndex)
	}

	sbDir := eng.GetStorage().ControlMetadataEnginePath()
	if _, err := os.Stat(sbDir); err != nil {
		return errors.Wrapf(err, "engine %d metadata directory %q", engineIndex, sbDir)
	}

	if err := eng.RemoveSuperblock(); err != nil {
		if !os.IsNotExist(err) {
			return errors.Wrapf(err, "engine %d", engineIndex)
		}
		return nil
	}

	if err := common.SyncDir(sbDir); err != nil {
		return errors.Wrapf(err, "engine %d: fsync superblock dir %q", engineIndex, sbDir)
	}

	return nil
}

// WriteSuperblock writes a Superblock to storage.
func WriteSuperblock(sbPath string, sb *Superblock) error {
	data, err := sb.Marshal()
	if err != nil {
		return err
	}

	return errors.Wrapf(common.WriteFileAtomic(sbPath, data, daos.DefaultFilePerm),
		"Failed to write Superblock to %s", sbPath)
}

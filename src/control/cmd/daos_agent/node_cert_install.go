//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"os"
	"strings"
	"time"

	"github.com/google/uuid"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
)

// nodeCertInstallCmd puts a node certificate and its key where the agent will use them, then checks the result.
type nodeCertInstallCmd struct {
	baseNodeCertCmd
	KeepOriginal bool `long:"keep-original" description:"Leave the given files where they are once they are installed"`
	Args         struct {
		Cert string `positional-arg-name:"<certificate file>" required:"1"`
		Key  string `positional-arg-name:"[key file]"`
	} `positional-args:"yes"`

	poolUUID uuid.UUID
}

func sameFile(a, b string) bool {
	aInfo, err := os.Stat(a)
	if err != nil {
		return false
	}
	bInfo, err := os.Stat(b)
	if err != nil {
		return false
	}
	return os.SameFile(aInfo, bInfo)
}

// beforeSwitch installs the pair, which takes root unless the invoker already owns the directory.
// A pair that cannot work on this node is refused before anything is changed.
func (cmd *nodeCertInstallCmd) beforeSwitch(cfg *Config, owner *agentUser) error {
	if cfg.TransportConfig.AllowInsecure {
		return errors.New("node certificates cannot be used while transport security is disabled (allow_insecure)")
	}

	certSrc, keySrc := cmd.Args.Cert, cmd.Args.Key
	if keySrc == "" {
		base, ok := strings.CutSuffix(certSrc, ".crt")
		if !ok {
			return errors.Errorf("cannot tell which key goes with %s; give the key file as well", certSrc)
		}
		keySrc = base + ".key"
	}
	certPEM, err := os.ReadFile(certSrc)
	if err != nil {
		return err
	}
	keyPEM, err := os.ReadFile(keySrc)
	if err != nil {
		return err
	}

	machine, err := auth.GetMachineName()
	if err != nil {
		return err
	}
	insp := security.InspectNodeCertPEM(certPEM, keyPEM, machine, time.Now(), 0)
	if err := insp.Err(); err != nil {
		return errors.Wrapf(err, "%s cannot be used on this node", certSrc)
	}
	poolUUID, err := security.NodeCertPoolUUID(insp.Certificate)
	if err != nil {
		return errors.Wrapf(err, "%s cannot be used on this node", certSrc)
	}

	uid, gid := -1, -1
	if owner != nil {
		uid, gid = owner.uid, owner.gid
	}
	dir := cfg.CredentialConfig.NodeCertDir
	certDst, keyDst := security.NodeCertPaths(dir, poolUUID)
	inPlace := map[string]bool{certSrc: sameFile(certSrc, certDst), keySrc: sameFile(keySrc, keyDst)}
	if err := security.InstallNodeCert(dir, poolUUID, certPEM, keyPEM, uid, gid); err != nil {
		return err
	}
	cmd.Infof("installed the node certificate for pool %s in %s", poolUUID, dir)

	if !cmd.KeepOriginal {
		for _, src := range []string{certSrc, keySrc} {
			if inPlace[src] {
				continue
			}
			if err := os.Remove(src); err != nil {
				return errors.Wrap(err, "removing the original")
			}
		}
	}
	cmd.poolUUID = poolUUID
	return nil
}

func (cmd *nodeCertInstallCmd) Execute(_ []string) error {
	err := cmd.check(os.Stdout, []string{cmd.poolUUID.String()}, false)
	return errors.Wrap(err, "the certificate is installed, but")
}

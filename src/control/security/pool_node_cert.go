//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"bytes"
	"crypto"
	"crypto/x509"
	"fmt"
	"os"
	"os/user"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/google/uuid"
	"github.com/pkg/errors"
	"golang.org/x/sys/unix"

	"github.com/daos-stack/daos/src/control/logging"
)

// DefaultCertMaxClockSkew is tolerated on cert NotBefore and PoP timestamps.
const DefaultCertMaxClockSkew = 5 * time.Minute

var (
	// ErrCertInvalid covers parse, chain and CN policy failures.
	ErrCertInvalid = errors.New("node cert invalid")
	// ErrCertRevoked covers certs at or below their revocation watermark.
	ErrCertRevoked = errors.New("node cert revoked")
	// ErrInvalidInput covers malformed request fields.
	ErrInvalidInput = errors.New("invalid input")
	// ErrPoPInvalid covers payload binding and signature failures.
	ErrPoPInvalid = errors.New("proof-of-possession invalid")
	// ErrPoPStale covers timestamps outside the allowed clock skew.
	ErrPoPStale = errors.New("proof-of-possession stale")
	// ErrWatermarksInvalid covers a cert_watermarks property that cannot be decoded.
	ErrWatermarksInvalid = errors.New("cert watermarks unreadable")
	// ErrCertNotYetValid covers a cert whose NotBefore is beyond the skew tolerance.
	ErrCertNotYetValid = errors.New("node cert not yet valid")
	// ErrNodeCertNotDeployed covers a pool with no certificate file at all.
	ErrNodeCertNotDeployed = errors.New("no node certificate deployed")
)

// NodeCert is a loaded per-pool node certificate and key.
type NodeCert struct {
	PEM  []byte
	Cert *x509.Certificate
	Key  crypto.PrivateKey
}

// NodeCertLoader loads per-pool node certs from disk.
type NodeCertLoader struct {
	certsDir   string
	certsCache sync.Map
}

// NewNodeCertLoader returns a loader that reads <pool_uuid>.{crt,key} from dir.
func NewNodeCertLoader(dir string) *NodeCertLoader {
	return &NodeCertLoader{certsDir: dir}
}

// NodeCertPaths returns the paths of a pool's node certificate and key in dir.
func NodeCertPaths(dir string, poolUUID uuid.UUID) (certPath, keyPath string) {
	return filepath.Join(dir, poolUUID.String()+".crt"), filepath.Join(dir, poolUUID.String()+".key")
}

// DeployedNodeCertPools returns the pools with a node certificate in dir.
func DeployedNodeCertPools(dir string) ([]uuid.UUID, error) {
	entries, err := os.ReadDir(dir)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, errors.Wrap(err, "node cert directory")
	}

	var pools []uuid.UUID
	for _, entry := range entries {
		name, isCert := strings.CutSuffix(entry.Name(), ".crt")
		if !isCert {
			continue
		}
		if poolUUID, err := uuid.Parse(name); err == nil && poolUUID.String() == name {
			pools = append(pools, poolUUID)
		}
	}
	return pools, nil
}

// fileSig detects a changed file without reading it.
type fileSig struct {
	mtime time.Time
	size  int64
}

type cachedNodeCert struct {
	cert    *NodeCert
	certSig fileSig
	keySig  fileSig
}

func statSig(path string) (fileSig, error) {
	fi, err := os.Stat(path)
	if err != nil {
		return fileSig{}, err
	}
	return fileSig{mtime: fi.ModTime(), size: fi.Size()}, nil
}

// Load returns the pool's cert and key, from cache while the files are unchanged.
func (l *NodeCertLoader) Load(log logging.Logger, poolUUID uuid.UUID) (*NodeCert, error) {
	uuidStr := poolUUID.String()
	certPath, keyPath := NodeCertPaths(l.certsDir, poolUUID)

	certSig, err := statSig(certPath)
	if errors.Is(err, os.ErrNotExist) {
		return nil, errors.Wrapf(ErrNodeCertNotDeployed, "pool %s", uuidStr)
	} else if err != nil {
		return nil, errors.Wrap(err, "stat node certificate")
	}
	keySig, err := statSig(keyPath)
	if err != nil {
		return nil, errors.Wrap(err, "stat node private key")
	}

	if v, ok := l.certsCache.Load(uuidStr); ok {
		c := v.(*cachedNodeCert)
		if c.certSig == certSig && c.keySig == keySig {
			return c.cert, nil
		}
		log.Debugf("node cert file for pool %s changed on disk; reloading", uuidStr)
	}

	insp := inspectNodeCertFiles(l.certsDir, poolUUID)
	if err := insp.filesErr(); err != nil {
		return nil, err
	}

	nc := &NodeCert{PEM: insp.PEM, Cert: insp.Certificate, Key: insp.PrivateKey}
	l.certsCache.Store(uuidStr, &cachedNodeCert{cert: nc, certSig: certSig, keySig: keySig})

	log.Debugf("loaded node cert for pool %s: CN=%s, expires=%s",
		uuidStr, nc.Cert.Subject.CommonName, nc.Cert.NotAfter.Format(time.RFC3339))

	return nc, nil
}

// VerifyCertKey verifies that the key is the private half of cert's public key.
func VerifyCertKey(key crypto.PrivateKey, cert *x509.Certificate) error {
	signer, ok := key.(crypto.Signer)
	if !ok {
		return errors.Wrapf(ErrInvalidInput, "unsupported private key type %T", key)
	}
	pub, ok := signer.Public().(interface{ Equal(crypto.PublicKey) bool })
	if !ok || !pub.Equal(cert.PublicKey) {
		return errors.Wrap(ErrCertInvalid, "private key does not match certificate")
	}
	return nil
}

// NodeCertFile is one file of a node cert deployment as found on disk.
type NodeCertFile struct {
	Path  string
	Mode  os.FileMode // zero when absent
	Owner string      // "" when absent
	Err   error
}

// NodeCertInspection records every problem with a pool's node cert deployment, not just the first.
type NodeCertInspection struct {
	Dir  NodeCertFile
	Cert NodeCertFile
	Key  NodeCertFile

	PEM         []byte
	Certificate *x509.Certificate // nil unless the cert file parsed
	PrivateKey  crypto.PrivateKey // nil unless the key file loaded

	CN       string
	Prefix   string
	Suffix   string
	CNErr    error
	Binding  error // nil for tenant certs
	Validity error
}

// setCert records the node certificate in pemData, or why it cannot be one.
func (insp *NodeCertInspection) setCert(pemData []byte) {
	insp.PEM = pemData
	insp.Certificate, insp.Cert.Err = parseCertificate(pemData)
	if insp.Cert.Err == nil {
		insp.Cert.Err = checkPoPKeyType(insp.Certificate)
	}
	insp.Cert.Err = errors.Wrap(insp.Cert.Err, "node certificate")
}

// setKey records the private key in pemData, or why it is not the certificate's.
func (insp *NodeCertInspection) setKey(pemData []byte) {
	insp.PrivateKey, insp.Key.Err = parsePrivateKey(pemData)
	if insp.Key.Err == nil {
		insp.Key.Err = VerifyCertKey(insp.PrivateKey, insp.Certificate)
	}
	insp.Key.Err = errors.Wrap(insp.Key.Err, "node private key")
}

// InspectNodeCertPEM examines a certificate and key that are not deployed yet, as InspectNodeCert would.
func InspectNodeCertPEM(certPEM, keyPEM []byte, machineName string, now time.Time, skew time.Duration) *NodeCertInspection {
	insp := &NodeCertInspection{}
	if insp.setCert(certPEM); insp.Cert.Err != nil {
		return insp
	}
	insp.setKey(keyPEM)
	insp.checkPolicy(machineName, now, skew)
	return insp
}

// InstallNodeCert writes a pool's node certificate and key into dir for the agent to load. The files are
// given to uid and gid, unless those are negative, and so is a directory it creates or that only its owner
// can use. Any other directory keeps its owner, as it may hold more than node certificates.
func InstallNodeCert(dir string, poolUUID uuid.UUID, certPEM, keyPEM []byte, uid, gid int) error {
	err := os.Mkdir(dir, 0700)
	created := err == nil
	if err != nil && !os.IsExist(err) {
		return err
	}

	d, err := os.OpenFile(dir, os.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
	if errors.Is(err, unix.ENOTDIR) || errors.Is(err, unix.ELOOP) {
		if fi, lErr := os.Lstat(dir); lErr == nil && fi.Mode()&os.ModeSymlink != 0 {
			return errors.Errorf("%s must be a directory, not a symbolic link", dir)
		}
		return errors.Errorf("%s is not a directory", dir)
	}
	if err != nil {
		return err
	}
	defer d.Close()

	info, err := d.Stat()
	if err != nil {
		return err
	}
	perm := info.Mode().Perm()
	if created || perm&0077 == 0 {
		if err := d.Chown(uid, gid); err != nil {
			return err
		}
	}
	if perm&0022 != 0 {
		if err := d.Chmod(info.Mode() &^ 0022); err != nil {
			return err
		}
	}

	dfd := int(d.Fd())
	certPath, keyPath := NodeCertPaths(dir, poolUUID)
	keyTmp, err := stageNodeCertFile(dfd, keyPEM, MaxUserOnlyKeyPerm, uid, gid)
	if err != nil {
		return errors.Wrap(err, "installing private key")
	}
	certTmp, err := stageNodeCertFile(dfd, certPEM, 0644, uid, gid)
	if err != nil {
		unix.Unlinkat(dfd, keyTmp, 0)
		return errors.Wrap(err, "installing certificate")
	}
	if err := unix.Renameat(dfd, keyTmp, dfd, filepath.Base(keyPath)); err != nil {
		unix.Unlinkat(dfd, keyTmp, 0)
		unix.Unlinkat(dfd, certTmp, 0)
		return errors.Wrap(err, "installing private key")
	}
	if err := unix.Renameat(dfd, certTmp, dfd, filepath.Base(certPath)); err != nil {
		unix.Unlinkat(dfd, certTmp, 0)
		return errors.Wrap(err, "installing certificate")
	}
	return d.Sync()
}

// stageNodeCertFile writes data to a new file in the directory open at dfd and returns the file's name.
func stageNodeCertFile(dfd int, data []byte, mode os.FileMode, uid, gid int) (name string, err error) {
	name = ".node_cert." + uuid.NewString()
	fd, err := unix.Openat(dfd, name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, uint32(mode))
	if err != nil {
		return "", err
	}
	f := os.NewFile(uintptr(fd), name)
	defer func() {
		if err != nil {
			f.Close()
			unix.Unlinkat(dfd, name, 0)
		}
	}()

	if err = f.Chown(uid, gid); err != nil {
		return "", err
	}
	if err = f.Chmod(mode); err != nil {
		return "", err
	}
	if _, err = f.Write(data); err != nil {
		return "", err
	}
	if err = f.Sync(); err != nil {
		return "", err
	}
	if err = f.Close(); err != nil {
		return "", err
	}
	return name, nil
}

// InspectNodeCert examines the deployment as presented from machineName at now.
func InspectNodeCert(dir string, poolUUID uuid.UUID, machineName string, now time.Time, skew time.Duration) *NodeCertInspection {
	insp := inspectNodeCertFiles(dir, poolUUID)
	if insp.Certificate != nil {
		insp.checkPolicy(machineName, now, skew)
	}
	return insp
}

func (insp *NodeCertInspection) checkPolicy(machineName string, now time.Time, skew time.Duration) {
	insp.CN = insp.Certificate.Subject.CommonName
	insp.Prefix, insp.Suffix, insp.CNErr = ParsePoolCertCN(insp.CN)
	if insp.CNErr == nil {
		insp.Binding = checkCNBinding(insp.Prefix, insp.Suffix, machineName)
	}
	insp.Validity = checkCertValidity(insp.Certificate, now, skew)
}

// Err is the first problem that makes the deployment unusable; not-yet-valid is left to the server's clock.
func (insp *NodeCertInspection) Err() error {
	if err := insp.filesErr(); err != nil {
		return err
	}
	switch {
	case insp.CNErr != nil:
		return insp.CNErr
	case insp.Binding != nil:
		return insp.Binding
	case insp.Validity != nil && !errors.Is(insp.Validity, ErrCertNotYetValid):
		return insp.Validity
	}
	return nil
}

func (insp *NodeCertInspection) filesErr() error {
	for _, f := range []NodeCertFile{insp.Dir, insp.Cert, insp.Key} {
		if f.Err != nil {
			return f.Err
		}
	}
	return nil
}

func statNodeCertFile(path string) NodeCertFile {
	f := NodeCertFile{Path: path}
	fi, err := os.Stat(path)
	if err != nil {
		f.Err = err
		return f
	}
	f.Mode = fi.Mode().Perm()
	f.Owner = "unknown"
	if uid, ok := fileOwner(fi); ok {
		f.Owner = fmt.Sprintf("uid %d", uid)
		if u, err := user.LookupId(fmt.Sprintf("%d", uid)); err == nil {
			f.Owner = u.Username
		}
	}
	return f
}

func fileOwner(fi os.FileInfo) (uint32, bool) {
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok {
		return 0, false
	}
	return st.Uid, true
}

func inspectNodeCertFiles(dir string, poolUUID uuid.UUID) *NodeCertInspection {
	insp := &NodeCertInspection{}
	certPath, keyPath := NodeCertPaths(dir, poolUUID)

	insp.Dir = statNodeCertFile(dir)
	if insp.Dir.Err == nil {
		insp.Dir.Err = ValidateCertDirectory(dir)
	}
	if insp.Dir.Err != nil {
		insp.Dir.Err = errors.Wrap(insp.Dir.Err, "node cert directory")
		insp.Cert, insp.Key = NodeCertFile{Path: certPath}, NodeCertFile{Path: keyPath}
		return insp
	}

	insp.Cert = statNodeCertFile(certPath)
	if errors.Is(insp.Cert.Err, os.ErrPermission) {
		// Only the directory can deny a stat of the file.
		insp.Dir.Err = errors.Wrap(insp.Cert.Err, "node cert directory")
		insp.Cert, insp.Key = NodeCertFile{Path: certPath}, NodeCertFile{Path: keyPath}
		return insp
	}
	var certPEM, keyPEM []byte
	if insp.Cert.Err == nil {
		certPEM, insp.Cert.Err = LoadPEMData(certPath, MaxCertPerm)
	}
	if insp.Cert.Err != nil {
		insp.Cert.Err = errors.Wrap(insp.Cert.Err, "node certificate")
	} else {
		insp.setCert(certPEM)
	}
	if insp.Cert.Err != nil {
		insp.Key = NodeCertFile{Path: keyPath}
		return insp
	}

	insp.Key = statNodeCertFile(keyPath)
	if insp.Key.Err == nil {
		keyPEM, insp.Key.Err = LoadPEMData(keyPath, MaxUserOnlyKeyPerm)
	}
	if insp.Key.Err != nil {
		insp.Key.Err = errors.Wrap(insp.Key.Err, "node private key")
	} else {
		insp.setKey(keyPEM)
	}
	return insp
}

func validateNodeCertForUse(cert *x509.Certificate, poolUUID uuid.UUID, machineName string, now time.Time) error {
	insp := &NodeCertInspection{Certificate: cert}
	insp.checkPolicy(machineName, now, 0)
	return errors.Wrapf(insp.Err(), "node cert for pool %s", poolUUID)
}

// checkCertValidity tolerates skew on NotBefore only.
func checkCertValidity(cert *x509.Certificate, now time.Time, skew time.Duration) error {
	if now.After(cert.NotAfter) {
		return errors.Wrapf(ErrCertInvalid, "expired at %s", cert.NotAfter.Format(time.RFC3339))
	}
	if now.Add(skew).Before(cert.NotBefore) {
		return errors.Wrapf(ErrCertNotYetValid, "notBefore=%s, now=%s",
			cert.NotBefore.Format(time.RFC3339), now.UTC().Format(time.RFC3339))
	}
	return nil
}

// VerifyNodeCertChain verifies cert to one of roots through one of the pool's CAs.
func VerifyNodeCertChain(cert *x509.Certificate, roots *x509.CertPool, bundle []byte, now time.Time) error {
	// crypto/x509 falls back to the host's trust store when Roots is nil.
	if roots == nil {
		return errors.Wrap(ErrInvalidInput, "no trust anchor")
	}
	poolCAs, err := parsePoolCABundle(bundle)
	if err != nil {
		return err
	}
	intermediates := x509.NewCertPool()
	for _, ca := range poolCAs {
		intermediates.AddCert(ca)
	}
	chains, err := cert.Verify(x509.VerifyOptions{
		Roots:         roots,
		Intermediates: intermediates,
		CurrentTime:   now,
		KeyUsages:     []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	})
	if err != nil {
		return errors.Wrapf(ErrCertInvalid, "chain validation: %s", err)
	}
	// A leaf the DAOS CA signed directly would otherwise verify on every pool.
	for _, chain := range chains {
		for _, ca := range poolCAs {
			if len(chain) > 1 && bytes.Equal(chain[1].Raw, ca.Raw) {
				return nil
			}
		}
	}
	return errors.Wrap(ErrCertInvalid, "chain validation: issuer is not one of the pool's CAs")
}

// CheckCertRevocation treats a cert issued at or before its CN's watermark as revoked.
func CheckCertRevocation(cert *x509.Certificate, cn string, watermarks CertWatermarks) error {
	if wm, ok := watermarks[cn]; ok && !cert.NotBefore.After(wm) {
		return errors.Wrapf(ErrCertRevoked,
			"cert for %q revoked (NotBefore=%s, watermark=%s)", cn,
			cert.NotBefore.Format(time.RFC3339), wm.Format(time.RFC3339))
	}
	return nil
}

// CertAndPoP binds the node cert to handleUUID; machineName must be the AUTH_SYS name revoke-by-CN keys on.
func (l *NodeCertLoader) CertAndPoP(log logging.Logger, poolUUID, handleUUID uuid.UUID, machineName string) (cert *NodeCert, pop, payload []byte, err error) {
	cert, err = l.Load(log, poolUUID)
	if err != nil {
		return nil, nil, nil, err
	}
	if err := validateNodeCertForUse(cert.Cert, poolUUID, machineName, time.Now()); err != nil {
		return nil, nil, nil, err
	}

	payload, err = buildPoPPayload(poolUUID, handleUUID)
	if err != nil {
		return nil, nil, nil, errors.Wrap(err, "building PoP payload")
	}
	pop, err = signPoP(cert.Key, payload)
	if err != nil {
		return nil, nil, nil, errors.Wrap(err, "signing PoP")
	}
	return cert, pop, payload, nil
}

// NodeCertPresentation is what the server holds when a node cert is presented at pool connect.
type NodeCertPresentation struct {
	Roots       *x509.CertPool // the DAOS CA
	PoolCA      []byte         // ca_cert property
	Cert        []byte         // PEM
	PoPSig      []byte
	PoPPayload  []byte // marshaled PoPPayload
	PoolUUID    uuid.UUID
	HandleUUID  uuid.UUID
	MachineName string // AUTH_SYS machine name
	Watermarks  []byte // cert_watermarks property, may be empty
	MaxSkew     time.Duration
	Now         time.Time
}

// Validate checks the cert and proof-of-possession.
func (p *NodeCertPresentation) Validate() error {
	cert, err := p.verifyCert()
	if err != nil {
		return err
	}
	return p.verifyProof(cert)
}

func parsePoolCABundle(bundle []byte) ([]*x509.Certificate, error) {
	entries, err := ParseCABundle(bundle)
	if err != nil {
		return nil, errors.Wrapf(ErrCertInvalid, "pool CA bundle: %s", err)
	}
	if len(entries) == 0 {
		return nil, errors.Wrap(ErrCertInvalid, "pool CA bundle contains no certificates")
	}
	cas := make([]*x509.Certificate, len(entries))
	for i, e := range entries {
		cas[i] = e.Cert
	}
	return cas, nil
}

func (p *NodeCertPresentation) verifyCert() (*x509.Certificate, error) {
	cert, err := parseCertificate(p.Cert)
	if err != nil {
		return nil, errors.Wrapf(ErrCertInvalid, "node cert: %s", err)
	}
	if err := checkPoPKeyType(cert); err != nil {
		return nil, err
	}

	if err := checkCertValidity(cert, p.Now, p.MaxSkew); err != nil {
		return nil, err
	}
	if err := VerifyNodeCertChain(cert, p.Roots, p.PoolCA, p.Now.Add(p.MaxSkew)); err != nil {
		return nil, err
	}

	cn := cert.Subject.CommonName
	prefix, suffix, err := ParsePoolCertCN(cn)
	if err != nil {
		return nil, errors.Wrapf(ErrCertInvalid, "CN policy: %s", err)
	}
	if err := checkCNBinding(prefix, suffix, p.MachineName); err != nil {
		return nil, err
	}

	if len(p.Watermarks) > 0 {
		watermarks, err := DecodeCertWatermarks(p.Watermarks)
		if err != nil {
			return nil, errors.Wrapf(ErrWatermarksInvalid, "%s", err)
		}
		if err := CheckCertRevocation(cert, cn, watermarks); err != nil {
			return nil, err
		}
	}

	return cert, nil
}

func (p *NodeCertPresentation) verifyProof(cert *x509.Certificate) error {
	if err := verifyPoP(cert.PublicKey, p.PoPPayload, p.PoPSig); err != nil {
		return errors.Wrapf(ErrPoPInvalid, "signature: %s", err)
	}

	payload, err := parsePoPPayload(p.PoPPayload)
	if err != nil {
		return errors.Wrapf(ErrInvalidInput, "PoP payload: %s", err)
	}

	if payload.PoolID() != p.PoolUUID {
		return errors.Wrap(ErrPoPInvalid,
			"payload pool UUID does not match request pool ID")
	}
	if payload.HandleID() != p.HandleUUID {
		return errors.Wrap(ErrPoPInvalid,
			"payload handle UUID does not match request handle ID")
	}

	skew := p.Now.Sub(payload.Time())
	if skew < 0 {
		skew = -skew
	}
	if skew > p.MaxSkew {
		return errors.Wrapf(ErrPoPStale,
			"timestamp skew too large: %s (max %s)", skew, p.MaxSkew)
	}

	return nil
}

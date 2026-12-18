//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"io"
	"net"
	"os"
	"os/user"
	"path/filepath"
	"strconv"
	"syscall"
	"time"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/cmdutil"
	"github.com/daos-stack/daos/src/control/lib/control"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
	"github.com/daos-stack/daos/src/control/system"
)

// nodeCertCmd groups the commands for this node's per-pool certificates.
type nodeCertCmd struct {
	Check   nodeCertCheckCmd   `command:"check" description:"Check the node certificates deployed on this node"`
	Install nodeCertInstallCmd `command:"install" description:"Install a node certificate and key for the agent on this node"`
}

// agentUser is the account the agent runs as.
type agentUser struct {
	name     string
	uid, gid int
	groups   []int
}

// agentState is what the agent's socket says of the agent.
type agentState struct {
	running bool
	uid     uint32
	err     error
}

// agentUserCmd is a command that runs as the agent's user.
type agentUserCmd interface {
	setAgentState(agentState)
	// beforeSwitch runs with the invoker's privileges; owner is nil unless the invoker is root.
	beforeSwitch(cfg *Config, owner *agentUser) error
}

type baseNodeCertCmd struct {
	configCmd
	ctlInvokerCmd
	cmdutil.LogCmd
	cmdutil.JSONOutputCmd

	agent agentState
}

func (cmd *baseNodeCertCmd) setAgentState(agent agentState) {
	cmd.agent = agent
}

func (cmd *baseNodeCertCmd) beforeSwitch(*Config, *agentUser) error {
	return nil
}

// nodeCertCheckCmd checks this node's certificate deployment against what its pools require.
type nodeCertCheckCmd struct {
	baseNodeCertCmd
	Args struct {
		Pool string `positional-arg-name:"[pool label or UUID]"`
	} `positional-args:"yes"`
}

type checkRow struct {
	Name  string `json:"name"`
	Value string `json:"value"`
	OK    bool   `json:"ok"`
	Warn  bool   `json:"warn,omitempty"`
}

type poolReport struct {
	Pool     string     `json:"pool"`
	Deployed bool       `json:"deployed"`
	Requires bool       `json:"requires_certs"`
	Checks   []checkRow `json:"checks"`
	Passed   bool       `json:"passed"`

	nothingToDo bool
}

type checkReport struct {
	Agent checkRow      `json:"agent"`
	Pools []*poolReport `json:"pools"`
}

func (r *poolReport) add(name, value string, ok bool) {
	r.Checks = append(r.Checks, checkRow{Name: name, Value: value, OK: ok})
	if !ok {
		r.Passed = false
	}
}

func (r *poolReport) pass(name, value string) { r.add(name, value, true) }
func (r *poolReport) fail(name, value string) { r.add(name, value, false) }
func (r *poolReport) warn(name, value string) {
	r.Checks = append(r.Checks, checkRow{Name: name, Value: value, OK: true, Warn: true})
}

// absent records a missing cert dir or file; it fails only when the pool requires certificates.
func (r *poolReport) absent(name, value string) {
	if r.Requires {
		r.fail(name, value+"; the pool requires node certificates")
		return
	}
	r.pass(name, value)
	r.nothingToDo = true
}

// runChecks reports each link between the deployed certificate and a successful connect, in evaluation order.
func (cmd *baseNodeCertCmd) runChecks(state *control.PoolNodeAuthState, msErr error) *poolReport {
	r := &poolReport{Passed: true}

	switch {
	case msErr != nil && !isPoolFailure(msErr):
		r.fail("management service", msErr.Error())
		return r
	case msErr != nil:
		r.fail("pool", msErr.Error())
		return r
	}
	r.pass("management service", "reachable")
	r.Pool = state.PoolUUID.String()
	r.Requires = state.Enabled()
	req := "does not require node certificates"
	if r.Requires {
		req = "requires node certificates"
	}
	r.pass("pool", fmt.Sprintf("%s (%s)", state.PoolUUID, req))

	now := time.Now()
	machine, machineErr := auth.GetMachineName()
	insp := security.InspectNodeCert(cmd.cfg.CredentialConfig.NodeCertDir, state.PoolUUID, machine, now, 0)

	if !r.reportFiles(insp) {
		return r
	}
	if !r.reportPolicy(insp, machine, machineErr, now) {
		return r
	}
	cmd.reportChain(r, state, insp, now)
	r.reportRevocation(state, insp)
	return r
}

func fileDesc(f security.NodeCertFile) string {
	return fmt.Sprintf("mode %#o, owner %s", f.Mode, f.Owner)
}

// isPoolFailure reports whether err is the queried pool's, not the management service's.
func isPoolFailure(err error) bool {
	var status daos.Status
	return system.IsPoolNotFound(err) || errors.As(err, &status)
}

// unreadable names the user that cannot read f and the mode and owner that keep it out.
func unreadable(name string, f security.NodeCertFile) string {
	return fmt.Sprintf("%s (%s; %s cannot read it)", name, fileDesc(f), currentUsername())
}

func (r *poolReport) reportFiles(insp *security.NodeCertInspection) bool {
	switch {
	case errors.Is(insp.Dir.Err, os.ErrNotExist):
		r.absent("cert dir", fmt.Sprintf("%s (does not exist)", insp.Dir.Path))
		return false
	case errors.Is(insp.Dir.Err, os.ErrPermission):
		r.fail("cert dir", unreadable(insp.Dir.Path, insp.Dir))
		return false
	case insp.Dir.Err != nil:
		r.fail("cert dir", errors.Cause(insp.Dir.Err).Error())
		return false
	}
	r.pass("cert dir", fmt.Sprintf("%s (exists)", insp.Dir.Path))

	r.Deployed = !errors.Is(insp.Cert.Err, os.ErrNotExist)
	switch {
	case !r.Deployed:
		r.absent("cert file", fmt.Sprintf("%s (not deployed)", filepath.Base(insp.Cert.Path)))
		return false
	case errors.Is(insp.Cert.Err, os.ErrPermission):
		r.fail("cert file", unreadable(filepath.Base(insp.Cert.Path), insp.Cert))
		return false
	case insp.Cert.Err != nil:
		r.fail("cert file", fmt.Sprintf("%s (%s)", insp.Cert.Path, insp.Cert.Err))
		return false
	}
	r.pass("cert file", fmt.Sprintf("%s  found, parses OK", filepath.Base(insp.Cert.Path)))

	if errors.Is(insp.Key.Err, os.ErrPermission) {
		r.fail("key file", unreadable(filepath.Base(insp.Key.Path), insp.Key))
		return false
	}
	if insp.Key.Err != nil {
		desc := insp.Key.Err.Error()
		if insp.Key.Mode != 0 {
			desc = fileDesc(insp.Key) + ", " + desc
		}
		r.fail("key file", fmt.Sprintf("%s (%s)", filepath.Base(insp.Key.Path), desc))
		return false
	}
	r.pass("key file", fmt.Sprintf("%s  found, %s, matches cert", filepath.Base(insp.Key.Path), fileDesc(insp.Key)))
	return true
}

func (r *poolReport) reportPolicy(insp *security.NodeCertInspection, machine string, machineErr error, now time.Time) bool {
	if insp.CNErr != nil {
		r.fail("CN", fmt.Sprintf("%q (%s)", insp.CN, insp.CNErr))
		return false
	}
	r.pass("CN", insp.CN)

	switch {
	case insp.Prefix != security.PoolCertCNPrefixNode:
		r.pass("machine name", "n/a (tenant certificate)")
	case machineErr != nil:
		r.fail("machine name", fmt.Sprintf("cannot determine local machine name: %s", machineErr))
	case insp.Binding != nil:
		r.fail("machine name", fmt.Sprintf("%s  (MISMATCH: cert is for %q)", machine, insp.Suffix))
	default:
		r.pass("machine name", fmt.Sprintf("%s  (match)", machine))
	}

	cert := insp.Certificate
	window := fmt.Sprintf("%s .. %s",
		cert.NotBefore.Format("2006-01-02"), cert.NotAfter.Format("2006-01-02"))
	switch {
	case errors.Is(insp.Validity, security.ErrCertNotYetValid):
		r.warn("validity", fmt.Sprintf("%s (not valid for another %s by this node's clock; the servers decide by their own)",
			window, cert.NotBefore.Sub(now).Round(time.Second)))
	case insp.Validity != nil:
		r.fail("validity", fmt.Sprintf("%s (%s)", window, insp.Validity))
	default:
		if w := cmdutil.CertExpiryWarning("certificate", cert.NotAfter, now); w != "" {
			r.warn("validity", fmt.Sprintf("%s (%s; reissue)", window, w))
		} else {
			r.pass("validity", fmt.Sprintf("%s (OK)", window))
		}
	}
	return true
}

func (cmd *baseNodeCertCmd) reportChain(r *poolReport, state *control.PoolNodeAuthState, insp *security.NodeCertInspection, now time.Time) {
	switch {
	case !state.Enabled():
		r.pass("chain", "not checked (pool has no CA)")
		return
	case insp.Validity != nil:
		r.pass("chain", "not checked (certificate is outside its validity period)")
		return
	}

	roots, err := cmd.cfg.TransportConfig.CAPool()
	if err != nil {
		r.fail("chain", fmt.Sprintf("cannot load DAOS CA (transport_config.ca_cert): %s", err))
		return
	}
	if roots == nil {
		r.fail("chain", "cannot verify: transport security is disabled (allow_insecure)")
		return
	}

	if err := security.VerifyNodeCertChain(insp.Certificate, roots, state.CABundle, now); err != nil {
		r.fail("chain", fmt.Sprintf("does not chain to the pool's current CA: %s", err))
		return
	}
	r.pass("chain", "verifies against the pool's current CA")
	for _, e := range state.CAs {
		what := fmt.Sprintf("pool CA %q", e.Cert.Subject.CommonName)
		if w := cmdutil.CertExpiryWarning(what, e.Cert.NotAfter, now); w != "" {
			r.warn("pool CA", w+"; rotate the pool CA with dmg pool node-auth add-ca")
		}
	}
}

func (r *poolReport) reportRevocation(state *control.PoolNodeAuthState, insp *security.NodeCertInspection) {
	if !state.Enabled() {
		return
	}
	if err := security.CheckCertRevocation(insp.Certificate, insp.CN, state.Watermarks); err != nil {
		r.fail("revocation", err.Error())
		return
	}
	r.pass("revocation", "not revoked")
}

// agentUID returns the user of the agent listening on the socket, as the kernel recorded it.
func agentUID(log logging.Logger, sockPath string) (uid uint32, running bool, err error) {
	conn, err := net.DialTimeout("unixpacket", sockPath, time.Second)
	if errors.Is(err, os.ErrNotExist) || errors.Is(err, syscall.ECONNREFUSED) {
		return 0, false, nil
	}
	if err != nil {
		return 0, false, err
	}
	defer conn.Close()

	info, err := security.DomainInfoFromUnixConn(log, conn.(*net.UnixConn))
	if err != nil {
		return 0, false, err
	}
	return info.Uid(), true, nil
}

func (cmd *baseNodeCertCmd) agentRow() checkRow {
	row := checkRow{Name: "agent"}
	switch {
	case cmd.agent.err != nil:
		row.Value = cmd.agent.err.Error()
	case !cmd.agent.running:
		row.Value = fmt.Sprintf("not running (nothing is listening on %s)", filepath.Join(cmd.cfg.RuntimeDir, agentSockName))
	default:
		row.Value, row.OK = "running", true
	}
	return row
}

func username(uid uint32) string {
	if u, err := user.LookupId(strconv.FormatUint(uint64(uid), 10)); err == nil {
		return u.Username
	}
	return fmt.Sprintf("uid %d", uid)
}

func currentUsername() string {
	return username(uint32(os.Geteuid()))
}

// pools returns the pool to check, or every pool with a certificate deployed when none was given.
func (cmd *nodeCertCheckCmd) pools() ([]string, error) {
	if cmd.Args.Pool != "" {
		return []string{cmd.Args.Pool}, nil
	}

	dir := cmd.cfg.CredentialConfig.NodeCertDir
	deployed, err := security.DeployedNodeCertPools(dir)
	if errors.Is(err, os.ErrPermission) {
		return nil, errors.Errorf("%s cannot read %s", currentUsername(), dir)
	}
	if err != nil {
		return nil, err
	}
	pools := make([]string, len(deployed))
	for i, poolUUID := range deployed {
		pools[i] = poolUUID.String()
	}
	return pools, nil
}

func (cmd *nodeCertCheckCmd) Execute(_ []string) error {
	pools, err := cmd.pools()
	if err != nil {
		return err
	}
	return cmd.check(os.Stdout, pools, cmd.Args.Pool == "")
}

var errNodeCertCheck = errors.New("node certificate check failed")

func printRows(out io.Writer, rows []checkRow) {
	for _, row := range rows {
		marker := ""
		if !row.OK {
			marker = "FAIL "
		} else if row.Warn {
			marker = "WARN "
		}
		fmt.Fprintf(out, "  %-20s %s%s\n", row.Name+":", marker, row.Value)
	}
}

// check reports to out on the agent and then on each pool; byPool heads each pool's report with its UUID.
func (cmd *baseNodeCertCmd) check(out io.Writer, pools []string, byPool bool) error {
	report := checkReport{Agent: cmd.agentRow(), Pools: make([]*poolReport, 0, len(pools))}
	var err error
	if !report.Agent.OK {
		err = errNodeCertCheck
	}
	text := !cmd.JSONOutputEnabled()
	if text {
		printRows(out, []checkRow{report.Agent})
	}

	for _, pool := range pools {
		state, msErr := control.GetPoolNodeAuthState(cmd.MustLogCtx(), cmd.ctlInvoker, pool)
		r := cmd.runChecks(state, msErr)
		if r.Pool == "" {
			r.Pool = pool
		}
		if !r.Passed {
			err = errNodeCertCheck
		}
		report.Pools = append(report.Pools, r)

		if text {
			if byPool {
				fmt.Fprintf(out, "Pool %s:\n", r.Pool)
			}
			printRows(out, r.Checks)
			if r.nothingToDo {
				fmt.Fprintln(out, "Pool does not require node certificates; nothing to do.")
			}
		}
		// Every other pool would wait out the same failure.
		if msErr != nil && !isPoolFailure(msErr) {
			break
		}
	}

	if !text {
		return cmd.OutputJSON(report, err)
	}
	if len(pools) == 0 {
		fmt.Fprintf(out, "No node certificates are deployed in %s.\n", cmd.cfg.CredentialConfig.NodeCertDir)
	}
	return err
}

// agentIdentity is how a node-cert command finds and takes on the agent's user.
type agentIdentity struct {
	euid     int
	agentUID func(log logging.Logger, sockPath string) (uid uint32, running bool, err error)
	keyOwner func(*security.TransportConfig) (uint32, error)
	become   func(*agentUser) error
}

func lookupAgentUser(uid uint32) (*agentUser, error) {
	u, err := user.LookupId(strconv.FormatUint(uint64(uid), 10))
	if err != nil {
		return nil, err
	}
	au := &agentUser{name: u.Username, uid: int(uid)}
	if au.gid, err = strconv.Atoi(u.Gid); err != nil {
		return nil, err
	}
	groupIDs, err := u.GroupIds()
	if err != nil {
		return nil, err
	}
	au.groups = make([]int, len(groupIDs))
	for i, id := range groupIDs {
		if au.groups[i], err = strconv.Atoi(id); err != nil {
			return nil, err
		}
	}
	return au, nil
}

// runAsAgentUser switches a command started by root to the user the agent runs as: the owner of the
// agent's key, which only that user or root can read, unless the agent that is running is root's.
func runAsAgentUser(log logging.Logger, cfg *Config, id agentIdentity, cmd agentUserCmd) error {
	var agent agentState
	agent.uid, agent.running, agent.err = id.agentUID(log, filepath.Join(cfg.RuntimeDir, agentSockName))
	cmd.setAgentState(agent)

	tc := cfg.TransportConfig
	if tc.AllowInsecure {
		return cmd.beforeSwitch(cfg, nil)
	}
	ownerUID, err := id.keyOwner(tc)
	if err != nil {
		return err
	}
	asRoot := ownerUID == 0 || agent.running && agent.uid == 0

	if id.euid != 0 {
		if asRoot || uint32(id.euid) != ownerUID {
			who := "root"
			if !asRoot {
				who += " or " + username(ownerUID)
			}
			return errors.Errorf("node-cert commands must be run as %s", who)
		}
		return cmd.beforeSwitch(cfg, nil)
	}

	var owner *agentUser
	if ownerUID != 0 {
		if owner, err = lookupAgentUser(ownerUID); err != nil {
			return errors.Wrapf(err, "owner of %s", tc.PrivateKeyPath)
		}
	}
	if err := cmd.beforeSwitch(cfg, owner); err != nil {
		return err
	}
	if asRoot {
		return nil
	}
	if err := id.become(owner); err != nil {
		return errors.Wrapf(err, "switching to user %s", owner.name)
	}
	log.Infof("running as %s, the owner of %s", owner.name, tc.PrivateKeyPath)
	return nil
}

func becomeUser(u *agentUser) error {
	if err := syscall.Setgroups(u.groups); err != nil {
		return err
	}
	if err := syscall.Setgid(u.gid); err != nil {
		return err
	}
	return syscall.Setuid(u.uid)
}

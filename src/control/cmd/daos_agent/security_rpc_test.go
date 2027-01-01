//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"context"
	"errors"
	"net"
	"os"
	"os/user"
	"syscall"
	"testing"
	"time"

	"github.com/google/go-cmp/cmp"
	"github.com/google/uuid"
	"golang.org/x/sys/unix"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/testing/protocmp"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/drpc"
	"github.com/daos-stack/daos/src/control/lib/daos"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/security"
	"github.com/daos-stack/daos/src/control/security/auth"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func TestAgent_SecurityModule_ID(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, defaultTestSecurityConfig())

	test.AssertEqual(t, mod.ID(), daos.ModuleSecurityAgent, "wrong drpc module")
}

func TestAgent_SecurityModule_GetMethod(t *testing.T) {
	for name, tc := range map[string]struct {
		methodID  int32
		expMethod drpc.Method
		expErr    error
	}{
		"request-cred": {
			methodID:  daos.MethodRequestCredentials.ID(),
			expMethod: daos.MethodRequestCredentials,
		},
		"unknown": {
			methodID: -1,
			expErr:   errors.New("method ID -1"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			parent := test.MustLogContext(t)
			log := logging.FromContext(parent)

			mod := NewSecurityModule(log, defaultTestSecurityConfig())

			method, err := mod.GetMethod(tc.methodID)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "", tc.expMethod, method)
		})
	}
}

func newTestSession(t *testing.T, log logging.Logger, conn net.Conn) *drpc.Session {
	svc := drpc.NewModuleService(log)
	return drpc.NewSession(conn, svc)
}

func defaultTestSecurityConfig() *securityConfig {
	return &securityConfig{
		transport:   &security.TransportConfig{AllowInsecure: true},
		credentials: &security.CredentialConfig{},
	}
}

func callRequestCreds(mod *SecurityModule, t *testing.T, log logging.Logger, conn net.Conn) ([]byte, error) {
	return mod.HandleCall(test.Context(t), newTestSession(t, log, conn), daos.MethodRequestCredentials, nil)
}

func setupTestUnixConn(t *testing.T) (*net.UnixConn, func()) {
	conn := make(chan *net.UnixConn)
	path, lisCleanup := test.SetupTestListener(t, conn)

	client := getClientConn(t, path)

	newConn := <-conn

	cleanup := func() {
		client.Close()
		newConn.Close()
		lisCleanup()
	}

	return newConn, cleanup
}

func getClientConn(t *testing.T, path string) drpc.DomainSocketClient {
	t.Helper()
	client := drpc.NewClientConnection(path)
	if err := client.Connect(test.Context(t)); err != nil {
		t.Fatalf("Failed to connect: %v", err)
	}
	return client
}

func expectCredResp(t *testing.T, respBytes []byte, expStatus int32, expCred bool) {
	t.Helper()

	if respBytes == nil {
		t.Error("Expected non-nil response")
	}

	resp := &auth.GetCredResp{}
	if err := proto.Unmarshal(respBytes, resp); err != nil {
		t.Fatalf("Couldn't unmarshal result: %v", err)
	}

	test.AssertEqual(t, resp.Status, expStatus, "status didn't match")

	test.AssertEqual(t, resp.Cred != nil, expCred, "credential expectation not met")
}

func TestAgentSecurityModule_RequestCreds_OK(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	// Set up a real unix socket so we can make a real connection
	conn, cleanup := setupTestUnixConn(t)
	defer cleanup()

	mod := NewSecurityModule(log, defaultTestSecurityConfig())
	respBytes, err := callRequestCreds(mod, t, log, conn)

	if err != nil {
		t.Errorf("Expected no error, got %+v", err)
	}

	expectCredResp(t, respBytes, 0, true)
}

func TestAgentSecurityModule_RequestCreds_NotUnixConn(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	mod := NewSecurityModule(log, defaultTestSecurityConfig())
	respBytes, err := callRequestCreds(mod, t, log, &net.TCPConn{})

	test.CmpErr(t, drpc.NewFailureWithMessage("connection is not a unix socket"), err)

	if respBytes != nil {
		t.Errorf("Expected no response, got: %v", respBytes)
	}
}

func TestAgentSecurityModule_RequestCreds_NotConnected(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	// Set up a real unix socket so we can make a real connection
	conn, cleanup := setupTestUnixConn(t)
	defer cleanup()
	conn.Close() // can't get uid/gid from a closed connection

	mod := NewSecurityModule(log, defaultTestSecurityConfig())
	respBytes, err := callRequestCreds(mod, t, log, conn)

	if err != nil {
		t.Errorf("Expected no error, got %+v", err)
	}

	expectCredResp(t, respBytes, int32(daos.MiscError), false)
}

func TestAgentSecurityModule_RequestCreds_BadConfig(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	// Set up a real unix socket so we can make a real connection
	conn, cleanup := setupTestUnixConn(t)
	defer cleanup()

	// Empty TransportConfig is incomplete
	mod := NewSecurityModule(log, &securityConfig{
		transport:   &security.TransportConfig{},
		credentials: &security.CredentialConfig{},
	})
	respBytes, err := callRequestCreds(mod, t, log, conn)

	if err != nil {
		t.Errorf("Expected no error, got %+v", err)
	}

	expectCredResp(t, respBytes, int32(daos.BadCert), false)
}

func TestAgentSecurityModule_RequestCreds_BadUid(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	// Set up a real unix socket so we can make a real connection
	conn, cleanup := setupTestUnixConn(t)
	defer cleanup()

	mod := NewSecurityModule(log, defaultTestSecurityConfig())
	mod.signCredential = func(_ context.Context, _ *auth.CredentialRequest) (*auth.Credential, error) {
		return nil, errors.New("LookupUserID")
	}
	respBytes, err := callRequestCreds(mod, t, log, conn)

	if err != nil {
		t.Errorf("Expected no error, got %+v", err)
	}

	expectCredResp(t, respBytes, int32(daos.MiscError), false)
}

func TestAgentSecurityModule_RequestCreds_BadBody(t *testing.T) {
	log, buf := logging.NewTestLogger(t.Name())
	defer test.ShowBufferOnFailure(t, buf)

	conn, cleanup := setupTestUnixConn(t)
	defer cleanup()

	mod := NewSecurityModule(log, defaultTestSecurityConfig())
	respBytes, err := mod.HandleCall(test.Context(t), newTestSession(t, log, conn),
		daos.MethodRequestCredentials, []byte("this is not a protobuf"))

	test.CmpErr(t, drpc.UnmarshalingPayloadFailure(), err)

	if respBytes != nil {
		t.Errorf("Expected no response, got: %v", respBytes)
	}
}

// deployNodeCert writes a node cert for the pool to dir, with the transport certs of the DAOS CA it chains to.
func deployNodeCert(t *testing.T, dir string, poolUUID uuid.UUID, cn string, notBefore, notAfter time.Time) (transport *security.TransportConfig, poolCAPEM []byte) {
	t.Helper()

	rootPEM, rootKey := sectest.NewCA(t, "Test DAOS CA", nil, nil)
	poolCA, err := security.GeneratePoolCA(poolUUID, sectest.ParseCert(t, rootPEM), rootKey, 0)
	if err != nil {
		t.Fatal(err)
	}
	leafPEM, leafKeyPEM := sectest.NewLeaf(t, cn, poolCA.Cert, poolCA.Key, notBefore, notAfter)
	certPath, keyPath := security.NodeCertPaths(dir, poolUUID)
	sectest.WriteCertFiles(t, certPath, keyPath, leafPEM, leafKeyPEM)

	transport = security.DefaultAgentTransportConfig()
	transport.CARootPath, transport.CertificatePath, transport.PrivateKeyPath =
		sectest.WriteTransportCerts(t, dir, rootPEM, rootKey)
	return transport, poolCA.CertPEM
}

func TestAgentSecurityModule_RequestCreds_PoolCert(t *testing.T) {
	machine, err := auth.GetMachineName()
	if err != nil {
		t.Fatal(err)
	}
	poolUUID := uuid.MustParse("12345678-1234-1234-1234-123456789abc")
	handleUUID := uuid.MustParse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee")
	tenantCN := security.PoolCertCNPrefixTenant + "team-a"

	for name, tc := range map[string]struct {
		cn        string
		setup     func(t *testing.T, dir string)
		poolID    []byte
		handleID  []byte
		expStatus daos.Status
		expCert   bool
	}{
		"tenant cert": {
			cn:      tenantCN,
			expCert: true,
		},
		"no cert": {},
		"node cert": {
			cn:      security.PoolCertCNPrefixNode + machine,
			expCert: true,
		},
		"other machine": {
			cn:        security.PoolCertCNPrefixNode + "someone-else",
			expStatus: daos.BadCert,
		},
		"key missing": {
			cn: tenantCN,
			setup: func(t *testing.T, dir string) {
				_, keyPath := security.NodeCertPaths(dir, poolUUID)
				if err := os.Remove(keyPath); err != nil {
					t.Fatal(err)
				}
			},
			expStatus: daos.BadCert,
		},
		"cert dir writable by group": {
			cn: tenantCN,
			setup: func(t *testing.T, dir string) {
				if err := os.Chmod(dir, 0770); err != nil {
					t.Fatal(err)
				}
			},
			expStatus: daos.BadCert,
		},
		"corrupt cert": {
			setup: func(t *testing.T, dir string) {
				certPath, keyPath := security.NodeCertPaths(dir, poolUUID)
				sectest.WriteCertFiles(t, certPath, keyPath, []byte("not a PEM"), []byte("not a PEM"))
			},
			expStatus: daos.BadCert,
		},
		"empty pool ID": {
			cn:        tenantCN,
			poolID:    []byte{},
			expStatus: daos.InvalidInput,
		},
		"short pool UUID": {
			cn:        tenantCN,
			poolID:    []byte{1, 2, 3},
			expStatus: daos.InvalidInput,
		},
		"bad handle UUID": {
			cn:        tenantCN,
			handleID:  []byte{1, 2, 3},
			expStatus: daos.InvalidInput,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			conn, cleanup := setupTestUnixConn(t)
			defer cleanup()

			dir, dirCleanup := test.CreateTestDir(t)
			defer dirCleanup()
			if tc.cn != "" {
				deployNodeCert(t, dir, poolUUID, tc.cn, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
			}
			if tc.setup != nil {
				tc.setup(t, dir)
			}
			cfg := defaultTestSecurityConfig()
			cfg.credentials.NodeCertDir = dir
			mod := NewSecurityModule(log, cfg)

			if tc.poolID == nil {
				tc.poolID = poolUUID[:]
			}
			if tc.handleID == nil {
				tc.handleID = handleUUID[:]
			}
			body, err := proto.Marshal(&auth.GetCredReq{PoolUuid: tc.poolID, HandleUuid: tc.handleID})
			if err != nil {
				t.Fatal(err)
			}

			respBytes, err := mod.HandleCall(test.Context(t), newTestSession(t, log, conn), daos.MethodRequestCredentials, body)
			if err != nil {
				t.Fatal(err)
			}
			resp := &auth.GetCredResp{}
			if err := proto.Unmarshal(respBytes, resp); err != nil {
				t.Fatal(err)
			}

			test.AssertEqual(t, int32(tc.expStatus), resp.Status, "status")
			test.AssertEqual(t, tc.expStatus == daos.Success, resp.Cred != nil, "credential")
			test.AssertEqual(t, tc.expCert, len(resp.NodeCert) > 0, "node cert")
			test.AssertEqual(t, tc.expCert, len(resp.PopSig) > 0, "PoP signature")
			test.AssertEqual(t, tc.expCert, len(resp.PopPayload) > 0, "PoP payload")
		})
	}
}

type signCredentialResp struct {
	cred *auth.Credential
	err  error
}

func TestAgent_SecurityRPC_getCredential(t *testing.T) {
	testCred := &auth.Credential{
		Token:  &auth.Token{Flavor: auth.Flavor_AUTH_SYS, Data: []byte("test-token")},
		Origin: "test-origin",
	}
	miscErrBytes, err := proto.Marshal(
		&auth.GetCredResp{
			Status: int32(daos.MiscError),
		},
	)
	if err != nil {
		t.Fatalf("Couldn't marshal misc error: %v", err)
	}
	successBytes, err := proto.Marshal(
		&auth.GetCredResp{
			Status: 0,
			Cred:   testCred,
		},
	)
	if err != nil {
		t.Fatalf("Couldn't marshal success: %v", err)
	}

	for name, tc := range map[string]struct {
		secCfg    *securityConfig
		responses []signCredentialResp
		expBytes  []byte
		expErr    error
	}{
		"lookup miss": {
			secCfg: defaultTestSecurityConfig(),
			responses: []signCredentialResp{
				{
					cred: nil,
					err:  user.UnknownUserIdError(unix.Getuid()),
				},
			},
			expBytes: miscErrBytes,
		},
		"lookup OK": {
			secCfg: func() *securityConfig {
				cfg := defaultTestSecurityConfig()
				cfg.credentials.ClientUserMap = security.ClientUserMap{
					uint32(unix.Getuid()): &security.MappedClientUser{
						User: "test-user",
					},
				}
				return cfg
			}(),
			responses: []signCredentialResp{
				{
					cred: nil,
					err:  user.UnknownUserIdError(unix.Getuid()),
				},
				{
					cred: testCred,
					err:  nil,
				},
			},
			expBytes: successBytes,
		},
		"lookup OK, but retried request fails": {
			secCfg: func() *securityConfig {
				cfg := defaultTestSecurityConfig()
				cfg.credentials.ClientUserMap = security.ClientUserMap{
					uint32(unix.Getuid()): &security.MappedClientUser{
						User: "test-user",
					},
				}
				return cfg
			}(),
			responses: []signCredentialResp{
				{
					cred: nil,
					err:  user.UnknownUserIdError(unix.Getuid()),
				},
				{
					cred: nil,
					err:  errors.New("oops"),
				},
			},
			expBytes: miscErrBytes,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			// Set up a real unix socket so we can make a real connection
			conn, cleanup := setupTestUnixConn(t)
			defer cleanup()

			mod := NewSecurityModule(log, tc.secCfg)
			mod.signCredential = func() credSignerFn {
				var idx int
				return func(_ context.Context, req *auth.CredentialRequest) (*auth.Credential, error) {
					defer func() {
						if idx < len(tc.responses)-1 {
							idx++
						}
					}()
					t.Logf("returning response %d: %+v", idx, tc.responses[idx])
					return tc.responses[idx].cred, tc.responses[idx].err
				}
			}()

			respBytes, gotErr := callRequestCreds(mod, t, log, conn)
			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}
			if diff := cmp.Diff(tc.expBytes, respBytes); diff != "" {
				t.Errorf("unexpected response (-want +got):\n%s", diff)
			}
		})
	}
}

func TestAgent_SecurityCachedCredentials(t *testing.T) {
	cred0 := &auth.Credential{
		Token:  &auth.Token{Flavor: auth.Flavor_AUTH_SYS, Data: []byte("user,group1,group2")},
		Origin: "test-origin",
	}
	cred1 := &auth.Credential{
		Token:  &auth.Token{Flavor: auth.Flavor_AUTH_SYS, Data: []byte("user,group1,group3")},
		Origin: "test-origin",
	}

	for name, tc := range map[string]struct {
		lifetime  time.Duration
		req       *auth.CredentialRequest
		responses []signCredentialResp
		exp       *auth.Credential
	}{
		"cache hit": {
			lifetime: time.Second,
			req: &auth.CredentialRequest{
				DomainInfo: security.InitDomainInfo(&syscall.Ucred{Uid: 1234, Gid: 5678}, ""),
			},
			responses: []signCredentialResp{
				{
					cred: cred0,
					err:  nil,
				},
				{
					cred: cred1,
					err:  nil,
				},
			},
			exp: cred0,
		},
		"expired entry": {
			lifetime: time.Nanosecond,
			req: &auth.CredentialRequest{
				DomainInfo: security.InitDomainInfo(&syscall.Ucred{Uid: 1234, Gid: 5678}, ""),
			},
			responses: []signCredentialResp{
				{
					cred: cred0,
					err:  nil,
				},
				{
					cred: cred1,
					err:  nil,
				},
			},
			exp: cred1,
		},
	} {
		t.Run(name, func(t *testing.T) {
			log, buf := logging.NewTestLogger(t.Name())
			defer test.ShowBufferOnFailure(t, buf)

			cfg := defaultTestSecurityConfig()
			cfg.credentials.CacheExpiration = tc.lifetime
			mod := NewSecurityModule(log, cfg)
			mod.credCache.cacheMissFn = func() func(_ context.Context, req *auth.CredentialRequest) (*auth.Credential, error) {
				var idx int
				return func(_ context.Context, req *auth.CredentialRequest) (*auth.Credential, error) {
					defer func() {
						if idx < len(tc.responses)-1 {
							idx++
						}
					}()
					t.Logf("returning response %d: %+v", idx, tc.responses[idx])
					return tc.responses[idx].cred, tc.responses[idx].err
				}
			}()

			// Prime the cache with a single entry.
			_, err := mod.credCache.getSignedCredential(test.Context(t), tc.req)
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			// Request a second time with the same credentials.
			cred, err := mod.credCache.getSignedCredential(test.Context(t), tc.req)
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			cmpOpts := cmp.Options{
				protocmp.Transform(),
			}
			if diff := cmp.Diff(tc.exp, cred, cmpOpts...); diff != "" {
				t.Errorf("unexpected credential (-want +got):\n%s", diff)
			}
		})
	}
}

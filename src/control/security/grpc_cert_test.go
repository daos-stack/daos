//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"context"
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/mldsa"
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/peer"
	"google.golang.org/protobuf/types/known/timestamppb"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/fault"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/google/go-cmp/cmp/cmpopts"
	"github.com/pkg/errors"
)

type genKeypairFn func() (crypto.PublicKey, crypto.PrivateKey, error)

func createCA(t *testing.T, gen genKeypairFn) (*x509.Certificate, crypto.PrivateKey) {
	t.Helper()

	return createCert(t, "DAOS CA", nil, nil, gen)
}

func createCert(t *testing.T, commonName string, parent *x509.Certificate, signer crypto.Signer, gen genKeypairFn) (*x509.Certificate, crypto.PrivateKey) {
	t.Helper()

	pub, key, err := gen()
	if err != nil {
		t.Fatal(err)
	}

	template := &x509.Certificate{
		NotBefore: time.Now(),
		NotAfter:  time.Now().Add(5 * time.Minute), // plenty of time even on a slow-running VM
		Subject: pkix.Name{
			Organization: []string{"DAOS"},
		},
		KeyUsage:    x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth, x509.ExtKeyUsageServerAuth},
	}

	if parent == nil {
		// self-signed CA
		template.IsCA = true
		template.KeyUsage |= x509.KeyUsageCertSign
		template.BasicConstraintsValid = true

		parent = template
		signer = key.(crypto.Signer)
	}
	template.Subject.CommonName = commonName
	certBytes, err := x509.CreateCertificate(rand.Reader, template, parent, pub, signer)
	if err != nil {
		t.Fatal(err)
	}

	cert, err := x509.ParseCertificate(certBytes)
	if err != nil {
		t.Fatal(err)
	}
	return cert, key
}

func writeCert(t *testing.T, cert *x509.Certificate, path string) {
	t.Helper()

	bytes := pem.EncodeToMemory(&pem.Block{
		Type:  "CERTIFICATE",
		Bytes: cert.Raw,
	})
	if err := os.WriteFile(path, bytes, MaxCertPerm); err != nil {
		t.Fatal(err)
	}
}

func writePrivateKey(t *testing.T, priv crypto.PrivateKey, path string) {
	t.Helper()

	keyBytes, err := x509.MarshalPKCS8PrivateKey(priv)
	if err != nil {
		t.Fatal(err)
	}

	bytes := pem.EncodeToMemory(&pem.Block{
		Type:  "PRIVATE KEY",
		Bytes: keyBytes,
	})
	if err := os.WriteFile(path, bytes, MaxUserOnlyKeyPerm); err != nil {
		t.Fatal(err)
	}
}

type tlsCfgOverride struct {
	ciphersuites []uint16
	curvePrefs   []tls.CurveID
}

func customTransportCred(log logging.Logger, cfg *TransportConfig, genTLSCfg func(logging.Logger, *TransportConfig) *tls.Config, overrideCfg *tlsCfgOverride) (credentials.TransportCredentials, error) {
	err := cfg.PreLoadCertData()
	if err != nil {
		return nil, err
	}

	tlsCfg := genTLSCfg(log, cfg)
	tlsCfg.CipherSuites = overrideCfg.ciphersuites
	tlsCfg.CurvePreferences = overrideCfg.curvePrefs
	creds := credentials.NewTLS(tlsCfg)
	return creds, nil
}

func genRSAKeys() (crypto.PublicKey, crypto.PrivateKey, error) {
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return nil, nil, err
	}
	return &key.PublicKey, key, nil
}

func genECDSAKeys() (crypto.PublicKey, crypto.PrivateKey, error) {
	key, err := ecdsa.GenerateKey(elliptic.P384(), rand.Reader)
	if err != nil {
		return nil, nil, err
	}
	return &key.PublicKey, key, nil
}

func genED25519Keys() (crypto.PublicKey, crypto.PrivateKey, error) {
	return ed25519.GenerateKey(rand.Reader)
}

func genMLDSAKeys() (crypto.PublicKey, crypto.PrivateKey, error) {
	key, err := mldsa.GenerateKey(mldsa.MLDSA65())
	if err != nil {
		return nil, nil, err
	}
	return key.PublicKey(), key, nil
}

// basic handshake to verify communications between server and client TLS configs in grpc
func TestSecurity_grpc_TLS_handshake(t *testing.T) {
	for name, tc := range map[string]struct {
		genKey           genKeypairFn
		clientForceTLS12 bool
		serverForceTLS12 bool
		clientOverride   *tlsCfgOverride
		serverOverride   *tlsCfgOverride
		expErr           error
		expSuite         []uint16
		expCurveID       tls.CurveID
	}{
		"TLS 1.3 RSA": {
			genKey: genRSAKeys,
			expSuite: []uint16{
				// Automatically chosen by Go crypto library. Could be any of these.
				tls.TLS_AES_256_GCM_SHA384,
				tls.TLS_AES_128_GCM_SHA256,
				tls.TLS_CHACHA20_POLY1305_SHA256,
			},
			expCurveID: tls.SecP384r1MLKEM1024,
		},
		"TLS 1.3 ECDSA": {
			genKey: genECDSAKeys,
			expSuite: []uint16{
				tls.TLS_AES_256_GCM_SHA384,
				tls.TLS_AES_128_GCM_SHA256,
				tls.TLS_CHACHA20_POLY1305_SHA256,
			},
			expCurveID: tls.SecP384r1MLKEM1024,
		},
		"TLS 1.3 ED25519": {
			genKey: genED25519Keys,
			expSuite: []uint16{
				tls.TLS_AES_256_GCM_SHA384,
				tls.TLS_AES_128_GCM_SHA256,
				tls.TLS_CHACHA20_POLY1305_SHA256,
			},
			expCurveID: tls.SecP384r1MLKEM1024,
		},
		"TLS 1.3 ML-DSA": {
			genKey: genMLDSAKeys,
			expSuite: []uint16{
				tls.TLS_AES_256_GCM_SHA384,
				tls.TLS_AES_128_GCM_SHA256,
				tls.TLS_CHACHA20_POLY1305_SHA256,
			},
			expCurveID: tls.SecP384r1MLKEM1024,
		},
		"TLS 1.2 server no interop": {
			genKey:           genRSAKeys,
			serverForceTLS12: true,
			expErr:           errors.New("protocol version"),
		},
		"TLS 1.2 client no interop": {
			genKey:           genRSAKeys,
			clientForceTLS12: true,
			expErr:           errors.New("protocol version"),
		},
		"force TLS 1.2 RSA": {
			genKey:           genRSAKeys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			expSuite:         []uint16{tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384},
			expCurveID:       tls.CurveP384,
		},
		"force TLS 1.2 ECDSA": {
			genKey:           genECDSAKeys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			expSuite:         []uint16{tls.TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384},
			expCurveID:       tls.CurveP384,
		},
		"force TLS 1.2 ed25519": {
			genKey:           genED25519Keys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			expSuite:         []uint16{tls.TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384},
			expCurveID:       tls.CurveP384,
		},
		"force TLS 1.2 ML-DSA does not work": {
			genKey:           genMLDSAKeys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			expErr:           errors.New("handshake failed"),
		},
		"TLS 1.2 client deprecated ciphersuite": { // pre-2.8.2
			genKey:           genRSAKeys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			clientOverride: &tlsCfgOverride{
				ciphersuites: []uint16{tls.TLS_RSA_WITH_AES_256_GCM_SHA384},
			},
			expErr: errors.New("handshake failure"),
		},
		"TLS 1.2 server deprecated ciphersuite": { // pre-2.8.2
			genKey:           genRSAKeys,
			clientForceTLS12: true,
			serverForceTLS12: true,
			serverOverride: &tlsCfgOverride{
				ciphersuites: []uint16{tls.TLS_RSA_WITH_AES_256_GCM_SHA384},
			},
			expErr: errors.New("handshake failure"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := test.MustLogContext(t)
			log := logging.FromContext(ctx)

			caCert, caKey := createCA(t, tc.genKey)
			caSigner, ok := caKey.(crypto.Signer)
			if !ok {
				t.Fatalf("bad CA key type %T can't be used as signer", caKey)
			}
			srvCert, srvKey := createCert(t, "server", caCert, caSigner, tc.genKey)
			cliCert, cliKey := createCert(t, "agent", caCert, caSigner, tc.genKey)

			// write to filesystem
			testDir, cleanupDir := test.CreateTestDir(t)
			defer cleanupDir()

			rootCAPath := filepath.Join(testDir, "daosCA.crt")
			writeCert(t, caCert, rootCAPath)

			srvCertPath := filepath.Join(testDir, "server.crt")
			writeCert(t, srvCert, srvCertPath)
			srvKeyPath := filepath.Join(testDir, "server.key")
			writePrivateKey(t, srvKey, srvKeyPath)
			cliCertPath := filepath.Join(testDir, "agent.crt")
			writeCert(t, cliCert, cliCertPath)
			cliKeyPath := filepath.Join(testDir, "agent.key")
			writePrivateKey(t, cliKey, cliKeyPath)

			// set up transport configs for server and client
			srvCfg := DefaultServerTransportConfig()
			srvCfg.CertificateConfig.CARootPath = rootCAPath
			srvCfg.CertificateConfig.CertificatePath = srvCertPath
			srvCfg.CertificateConfig.PrivateKeyPath = srvKeyPath
			srvCfg.CertificateConfig.ClientCertDir = testDir
			srvCfg.ForceTLS12 = tc.serverForceTLS12

			cliCfg := DefaultAgentTransportConfig()
			cliCfg.CertificateConfig.CARootPath = rootCAPath
			cliCfg.CertificateConfig.CertificatePath = cliCertPath
			cliCfg.CertificateConfig.PrivateKeyPath = cliKeyPath
			cliCfg.CertificateConfig.ClientCertDir = testDir
			cliCfg.ForceTLS12 = tc.clientForceTLS12

			srvCred, err := GetServerTransportCredentials(log, srvCfg)
			if tc.serverOverride != nil {
				srvCred, err = customTransportCred(log, srvCfg, serverTLSConfig, tc.serverOverride)
			}
			if err != nil {
				if faultErr, ok := err.(*fault.Fault); ok {
					t.Fatal(faultErr.Reason)
				}
				t.Fatal(err)
			}

			cliCred, err := GetClientTransportCredentials(log, cliCfg)
			if err != nil {
				t.Fatal(err)
			}
			if tc.clientOverride != nil {
				cliCred, err = customTransportCred(log, cliCfg, clientTLSConfig, tc.clientOverride)
			}
			if err != nil {
				if faultErr, ok := err.(*fault.Fault); ok {
					t.Fatal(faultErr.Reason)
				}
				t.Fatal(err)
			}

			pbNow := timestamppb.Now()

			// stand up server
			srv := grpc.NewServer(grpc.Creds(srvCred), grpc.UnknownServiceHandler(func(srv any, stream grpc.ServerStream) error {
				return stream.SendMsg(pbNow)
			}))

			lis, err := net.Listen("tcp", "localhost:0") // let the OS choose the port
			if err != nil {
				t.Fatal(err)
			}
			defer lis.Close()

			go srv.Serve(lis)
			defer srv.Stop()

			// set up client
			cli, err := grpc.NewClient(lis.Addr().String(), grpc.WithTransportCredentials(cliCred))
			if err != nil {
				t.Fatal(err)
			}
			defer cli.Close()

			t.Logf("client state after creation: %s", cli.GetState())
			var resp timestamppb.Timestamp
			var peerInfo peer.Peer
			err = cli.Invoke(context.Background(), "/Dont/Care", &timestamppb.Timestamp{}, &resp, grpc.Peer(&peerInfo))
			t.Logf("client state after invoke: %s", cli.GetState())

			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			t.Logf("response: %s", resp.AsTime().String())
			test.CmpAny(t, "response", pbNow, &resp, cmpopts.IgnoreUnexported(timestamppb.Timestamp{}))

			tlsInfo, ok := peerInfo.AuthInfo.(credentials.TLSInfo)
			if !ok {
				t.Fatalf("unexpected auth info type %T", peerInfo.AuthInfo)
			}
			t.Logf("ciphersuite: %s", tls.CipherSuiteName(tlsInfo.State.CipherSuite))
			var foundSuite bool
			expSuiteStrs := make([]string, 0, len(tc.expSuite))
			for _, expSuite := range tc.expSuite {
				if expSuite == tlsInfo.State.CipherSuite {
					foundSuite = true
					break
				}
				expSuiteStrs = append(expSuiteStrs, tls.CipherSuiteName(expSuite))
			}
			if !foundSuite {
				t.Fatalf("did not find negotiated ciphersuite %s in list of expected ciphersuites: %s",
					tls.CipherSuiteName(tlsInfo.State.CipherSuite), strings.Join(expSuiteStrs, ", "))
			}

			t.Logf("key exchange mechanism: %s", tlsInfo.State.CurveID)
			test.CmpAny(t, "unexpected curve ID", tc.expCurveID, tlsInfo.State.CurveID)
		})
	}
}

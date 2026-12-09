//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/x509"
	"encoding/pem"
	"io/fs"
	"os"
	"path/filepath"
	"testing"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
	sectest "github.com/daos-stack/daos/src/control/security/test"
)

func TestSecurity_LoadPEMDAta(t *testing.T) {
	writeValidPEMFile := func(t *testing.T, path string) {
		t.Helper()

		key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
		if err != nil {
			t.Fatal(err)
		}

		f, err := os.Create(path)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()

		if err := pem.Encode(f, &pem.Block{
			Type:  "PRIVATE KEY",
			Bytes: key.X.Bytes(),
		}); err != nil {
			t.Fatal(err)
		}
	}

	for name, tc := range map[string]struct {
		writeFile func(t *testing.T, path string)
		filePerms os.FileMode
		expErr    error
	}{
		"good perms": {
			filePerms: MaxCertPerm,
		},
		"tighter perms": {
			filePerms: 0444,
		},
		"too permissive": {
			filePerms: 0777,
			expErr:    errors.New("insecure permissions"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			filePath := filepath.Join(dir, "test.pem")

			if tc.writeFile == nil {
				tc.writeFile = writeValidPEMFile
			}
			tc.writeFile(t, filePath)

			if err := os.Chmod(filePath, tc.filePerms); err != nil {
				t.Fatal(err)
			}

			_, err := LoadPEMData(filePath, MaxCertPerm)

			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestSecurity_LoadPrivateKey(t *testing.T) {
	for name, tc := range map[string]struct {
		genKey func(t *testing.T, path string) crypto.PrivateKey
		expErr error
	}{
		"rsa 3072": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				key, err := rsa.GenerateKey(rand.Reader, 3072)
				if err != nil {
					t.Fatal(err)
				}
				writePrivateKey(t, key, path)
				return key
			},
		},
		"ecdsa": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				writePrivateKey(t, key, path)
				return key
			},
		},
		"ed25519": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				_, key, err := ed25519.GenerateKey(rand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				writePrivateKey(t, key, path)
				return key
			},
		},
		"bad permissions": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				key, err := rsa.GenerateKey(rand.Reader, 3072)
				if err != nil {
					t.Fatal(err)
				}
				writePrivateKey(t, key, path)
				if err := os.Chmod(path, 0777); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("insecure permissions"),
		},
		"malformed": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if _, err := f.Write([]byte("garbage")); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxUserOnlyKeyPerm); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("does not contain PEM data"),
		},
		"multiple PEM blocks": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				key1, err := rsa.GenerateKey(rand.Reader, 3072)
				if err != nil {
					t.Fatal(err)
				}

				key2, err := rsa.GenerateKey(rand.Reader, 3072)
				if err != nil {
					t.Fatal(err)
				}

				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if err := pem.Encode(f, &pem.Block{
					Type:  "PRIVATE KEY",
					Bytes: key1.N.Bytes(),
				}); err != nil {
					t.Fatal(err)
				}

				if _, err := f.Write([]byte("\n")); err != nil {
					t.Fatal(err)
				}

				if err := pem.Encode(f, &pem.Block{
					Type:  "PRIVATE KEY",
					Bytes: key2.N.Bytes(),
				}); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxUserOnlyKeyPerm); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("one key"),
		},
		"not a private key": {
			genKey: func(t *testing.T, path string) crypto.PrivateKey {
				cert, _ := createCA(t, genRSAKeys)

				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if err := pem.Encode(f, &pem.Block{
					Type:  "CERTIFICATE",
					Bytes: cert.Raw,
				}); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxUserOnlyKeyPerm); err != nil {
					t.Fatal(err)
				}

				return nil
			},
			expErr: errors.New("not a Private Key"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			path := filepath.Join(dir, "test.key")
			wantKey := tc.genKey(t, path)

			gotKey, err := LoadPrivateKey(path)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "unexpected key returned", wantKey, gotKey)
		})
	}
}

func TestSecurity_LoadCertificate(t *testing.T) {
	for name, tc := range map[string]struct {
		genCert func(t *testing.T, path string) *x509.Certificate
		expErr  error
	}{
		"rsa 3072": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				cert, _ := createCA(t, genRSAKeys)
				writeCert(t, cert, path)
				return cert
			},
		},
		"ecdsa": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				cert, _ := createCA(t, genECDSAKeys)
				writeCert(t, cert, path)
				return cert
			},
		},
		"ed25519": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				cert, _ := createCA(t, genED25519Keys)
				writeCert(t, cert, path)
				return cert
			},
		},
		"bad permissions": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				cert, _ := createCA(t, genRSAKeys)
				writeCert(t, cert, path)
				if err := os.Chmod(path, 0777); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("insecure permissions"),
		},
		"malformed": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if _, err := f.Write([]byte("garbage")); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxUserOnlyKeyPerm); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("does not contain PEM data"),
		},
		"multiple PEM blocks": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				cert1, _ := createCA(t, genRSAKeys)
				cert2, _ := createCA(t, genRSAKeys)

				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if err := pem.Encode(f, &pem.Block{
					Type:  "CERTIFICATE",
					Bytes: cert1.Raw,
				}); err != nil {
					t.Fatal(err)
				}

				if _, err := f.Write([]byte("\n")); err != nil {
					t.Fatal(err)
				}

				if err := pem.Encode(f, &pem.Block{
					Type:  "CERTIFICATE",
					Bytes: cert2.Raw,
				}); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxUserOnlyKeyPerm); err != nil {
					t.Fatal(err)
				}
				return nil
			},
			expErr: errors.New("one cert"),
		},
		"not a cert": {
			genCert: func(t *testing.T, path string) *x509.Certificate {
				key, err := rsa.GenerateKey(rand.Reader, 3072)
				if err != nil {
					t.Fatal(err)
				}

				f, err := os.Create(path)
				if err != nil {
					t.Fatal(err)
				}
				defer f.Close()

				if err := pem.Encode(f, &pem.Block{
					Type:  "PRIVATE KEY",
					Bytes: key.N.Bytes(),
				}); err != nil {
					t.Fatal(err)
				}

				if err := os.Chmod(path, MaxCertPerm); err != nil {
					t.Fatal(err)
				}

				return nil
			},
			expErr: errors.New("malformed certificate"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanup := test.CreateTestDir(t)
			defer cleanup()

			path := filepath.Join(dir, "test.crt")
			wantCert := tc.genCert(t, path)

			gotCert, err := LoadCertificate(path)

			test.CmpErr(t, tc.expErr, err)
			test.CmpAny(t, "unexpected cert returned", wantCert, gotCert)
		})
	}
}

func TestSecurity_Pem_ValidateCertDirectory(t *testing.T) {
	for name, tc := range map[string]struct {
		perms  fs.FileMode
		notDir bool
		expErr error
	}{
		"max acceptable perms": {
			perms: MaxDirPerm,
		},
		"perms too open": {
			perms:  0777,
			expErr: errors.New("insecure permissions"),
		},
		"group writable": {
			perms:  0775,
			expErr: errors.New("insecure permissions"),
		},
		"not a directory": {
			perms:  MaxDirPerm,
			notDir: true,
			expErr: errors.New("not a directory"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			dir, cleanupDir := test.CreateTestDir(t)
			defer cleanupDir()

			testDir := filepath.Join(dir, "test_dir")
			if err := os.Mkdir(testDir, tc.perms); err != nil {
				t.Fatal(err)
			}
			// Use chmod to set the permissions regardless of umask.
			if err := os.Chmod(testDir, tc.perms); err != nil {
				t.Fatal(err)
			}
			testFile := test.CreateTestFile(t, dir, "some content")

			path := testDir
			if tc.notDir {
				path = testFile
			}

			err := ValidateCertDirectory(path)

			test.CmpErr(t, tc.expErr, err)
		})
	}
}

func TestSecurity_LoadCertAndKey(t *testing.T) {
	dir, cleanup := test.CreateTestDir(t)
	defer cleanup()
	certPath, keyPath := sectest.WriteCAFiles(t, dir)

	for name, tc := range map[string]struct {
		certPath string
		keyPath  string
		expErr   error
	}{
		"success":      {certPath: certPath, keyPath: keyPath},
		"missing cert": {certPath: filepath.Join(dir, "missing.crt"), keyPath: keyPath, expErr: errors.New("loading certificate")},
		"missing key":  {certPath: certPath, keyPath: filepath.Join(dir, "missing.key"), expErr: errors.New("loading private key")},
		"key as cert":  {certPath: keyPath, keyPath: keyPath, expErr: errors.New("loading certificate")},
	} {
		t.Run(name, func(t *testing.T) {
			cert, key, err := LoadCertAndKey(tc.certPath, tc.keyPath)
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr != nil {
				return
			}

			if err := VerifyCertKey(key, cert); err != nil {
				t.Fatal(err)
			}
		})
	}
}

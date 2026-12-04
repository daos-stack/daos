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
	"crypto/mldsa"
	crand "crypto/rand"
	"crypto/rsa"
	mrand "math/rand"
	"testing"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/common/test"
)

func testSeededSigner() *TokenSigner {
	// This should ensure we get the same signature every time for testing purposes.
	r := mrand.New(mrand.NewSource(1))
	return &TokenSigner{
		randPool: r,
	}
}

// mockPrivateKey exists only to meet the crypto.PrivateKey interface without being a supported key type.
type mockPrivateKey struct{}

func (_ *mockPrivateKey) Public() crypto.PublicKey {
	return nil
}

func (_ *mockPrivateKey) Equal(_ crypto.PrivateKey) bool {
	return false
}

// mockPublicKey exists only to meet the crypto.PublicKey interface without being a supported key type.
type mockPublicKey struct{}

func (_ *mockPublicKey) Equal(_ crypto.PublicKey) bool {
	return false
}

func TestSecurity_TokenSigner_Sign_Verify(t *testing.T) {
	for name, tc := range map[string]struct {
		genKeys      func(*testing.T) (crypto.PublicKey, crypto.PrivateKey)
		expSignErr   error
		expVerifyErr error
	}{
		"rsa": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				key, err := rsa.GenerateKey(crand.Reader, 1024)
				if err != nil {
					t.Fatal(err)
				}
				return key.Public(), key
			},
		},
		"bad rsa sig": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				key1, err := rsa.GenerateKey(crand.Reader, 1024)
				if err != nil {
					t.Fatal(err)
				}
				key2, err := rsa.GenerateKey(crand.Reader, 1024)
				if err != nil {
					t.Fatal(err)
				}
				return key1.Public(), key2
			},
			expVerifyErr: errors.New("invalid"),
		},
		"ecdsa": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				key, err := ecdsa.GenerateKey(elliptic.P224(), crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				return key.Public(), key
			},
		},
		"bad ecdsa sig": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				key1, err := ecdsa.GenerateKey(elliptic.P224(), crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				key2, err := ecdsa.GenerateKey(elliptic.P224(), crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				return key1.Public(), key2
			},
			expVerifyErr: errors.New("invalid"),
		},
		"ed25519": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				pub, priv, err := ed25519.GenerateKey(crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				return &pub, &priv
			},
		},
		"bad ed25519 sig": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				pub, _, err := ed25519.GenerateKey(crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				_, priv, err := ed25519.GenerateKey(crand.Reader)
				if err != nil {
					t.Fatal(err)
				}
				return &pub, &priv
			},
			expVerifyErr: errors.New("invalid"),
		},
		"ml-dsa": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				priv, err := mldsa.GenerateKey(mldsa.MLDSA65())
				if err != nil {
					t.Fatal(err)
				}
				return priv.PublicKey(), priv
			},
		},
		"unsupported": {
			genKeys: func(t *testing.T) (crypto.PublicKey, crypto.PrivateKey) {
				return &mockPublicKey{}, &mockPrivateKey{}
			},
			expSignErr:   errors.New("unsupported"),
			expVerifyErr: errors.New("unsupported"),
		},
	} {
		t.Run(name, func(t *testing.T) {
			pubKey, privKey := tc.genKeys(t)
			data := []byte(`
	How doth the little crocodile
	 improve his shining tail,
	And pour the waters of the Nile
	 on every golden scale.`)

			tokenSigner := testSeededSigner()

			sig, err := tokenSigner.Sign(privKey, data)
			test.CmpErr(t, tc.expSignErr, err)

			err = tokenSigner.Verify(pubKey, data, sig)
			test.CmpErr(t, tc.expVerifyErr, err)
		})
	}
}

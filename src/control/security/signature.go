//
// (C) Copyright 2019-2021 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/mldsa"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha512"
	"fmt"
	"io"

	"github.com/pkg/errors"
)

// UnsupportedKeyError is a structured error used to indicate that the PublicKey
// or PrivateKey interface passed in represents a key type we do not support.
type UnsupportedKeyError struct {
	keyType string
}

// Error is the implementation of the error interface.
func (err *UnsupportedKeyError) Error() string {
	return "unsupported key type " + err.keyType
}

func unsupportedKeyErr(key any) error {
	return &UnsupportedKeyError{
		keyType: fmt.Sprintf("%T", key),
	}
}

// TokenSigner serves to encapsulate the functionality needed
// to sign and verify auth token signatures.
type TokenSigner struct {
	randPool io.Reader
}

// DefaultTokenSigner creates a TokenSigner with an instantiated entropy pool.
func DefaultTokenSigner() *TokenSigner {
	return &TokenSigner{
		randPool: rand.Reader,
	}
}

// Hash returns the SHA-512 hash of the byte array passed in.
func (s *TokenSigner) Hash(data []byte) ([]byte, error) {
	hash := sha512.New()
	if _, err := hash.Write(data); err != nil {
		return nil, errors.New("hash failed to write")
	}
	return hash.Sum(nil), nil
}

// Sign takes an unhashed set of bytes and hashes and signs the result with the
// key passed in.
func (s *TokenSigner) Sign(key crypto.PrivateKey, data []byte) ([]byte, error) {
	digest, err := s.Hash(data)
	if err != nil {
		return nil, err
	}

	if s.randPool == nil {
		s.randPool = rand.Reader
	}
	switch signingKey := key.(type) {
	case *rsa.PrivateKey:
		return rsa.SignPSS(s.randPool, signingKey, crypto.SHA512, digest, nil)
	case *ecdsa.PrivateKey:
		return ecdsa.SignASN1(s.randPool, signingKey, digest)
	case *ed25519.PrivateKey:
		return ed25519.Sign(*signingKey, digest), nil
	case *mldsa.PrivateKey:
		return signingKey.Sign(s.randPool, digest, nil)
	default:
		return nil, unsupportedKeyErr(key)
	}
}

// Verify takes an unhashed set of bytes and hashes the data and verifies the
// signature against the hash and the publickey passed in.
func (s *TokenSigner) Verify(key crypto.PublicKey, data []byte, sig []byte) error {
	digest, err := s.Hash(data)
	if err != nil {
		return err
	}

	switch signingKey := key.(type) {
	case *rsa.PublicKey:
		return errors.Wrap(rsa.VerifyPSS(signingKey, crypto.SHA512, digest, sig, nil), "invalid RSA signature")
	case *ecdsa.PublicKey:
		if valid := ecdsa.VerifyASN1(signingKey, digest, sig); !valid {
			return errors.New("invalid ECDSA signature")
		}
		return nil
	case *ed25519.PublicKey:
		if valid := ed25519.Verify(*signingKey, digest, sig); !valid {
			return errors.New("invalid ed25519 signature")
		}
		return nil
	case *mldsa.PublicKey:
		return errors.Wrap(mldsa.Verify(signingKey, digest, sig, nil), "invalid ML-DSA signature")
	default:
		return unsupportedKeyErr(key)
	}
}

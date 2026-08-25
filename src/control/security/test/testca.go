//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

// Package test mints the certificates production code cannot: roots, CAs with arbitrary names, dated leaves, and leaves over foreign keys.
package test

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/json"
	"encoding/pem"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// NewCA returns a CA cert (PEM) and key, self-signed when parent is nil.
func NewCA(t *testing.T, cn string, parent *x509.Certificate, parentKey *ecdsa.PrivateKey) ([]byte, *ecdsa.PrivateKey) {
	t.Helper()

	key, err := ecdsa.GenerateKey(elliptic.P384(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.Certificate{
		Subject:               pkix.Name{CommonName: cn},
		NotBefore:             time.Now().Add(-time.Minute),
		NotAfter:              time.Now().Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	if parent == nil {
		return mint(t, tmpl, key, nil, nil), key
	}
	return mint(t, tmpl, key, parent, parentKey), key
}

// NewLeaf issues a client cert and a fresh key (both PEM) valid from notBefore to notAfter.
func NewLeaf(t *testing.T, cn string, parent *x509.Certificate, parentKey crypto.Signer, notBefore, notAfter time.Time) (certPEM, keyPEM []byte) {
	t.Helper()

	key, err := ecdsa.GenerateKey(elliptic.P384(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	return mint(t, leafTemplate(cn, notBefore, notAfter), key, parent, parentKey), KeyPEM(t, key)
}

// NewLeafForKey issues a client cert (PEM) over key, self-signed when parent is nil.
func NewLeafForKey(t *testing.T, cn string, key crypto.Signer, parent *x509.Certificate, parentKey crypto.Signer) []byte {
	t.Helper()

	return mint(t, leafTemplate(cn, time.Now().Add(-time.Minute), time.Now().Add(time.Hour)), key, parent, parentKey)
}

func leafTemplate(cn string, notBefore, notAfter time.Time) *x509.Certificate {
	return &x509.Certificate{
		Subject:     pkix.Name{CommonName: cn},
		NotBefore:   notBefore,
		NotAfter:    notAfter,
		KeyUsage:    x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
}

func mint(t *testing.T, tmpl *x509.Certificate, key crypto.Signer, parent *x509.Certificate, parentKey crypto.Signer) []byte {
	t.Helper()

	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		t.Fatal(err)
	}
	tmpl.SerialNumber = serial
	if parent == nil {
		parent, parentKey = tmpl, key
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, parent, key.Public(), parentKey)
	if err != nil {
		t.Fatal(err)
	}
	return pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
}

// KeyPEM encodes a private key as PKCS#8 PEM.
func KeyPEM(t *testing.T, key crypto.PrivateKey) []byte {
	t.Helper()

	der, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		t.Fatal(err)
	}
	return pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: der})
}

// ParseCert parses the first CERTIFICATE block in a PEM bundle.
func ParseCert(t *testing.T, certPEM []byte) *x509.Certificate {
	t.Helper()

	block, _ := pem.Decode(certPEM)
	if block == nil {
		t.Fatal("pem.Decode returned nil block")
	}
	cert, err := x509.ParseCertificate(block.Bytes)
	if err != nil {
		t.Fatal(err)
	}
	return cert
}

// WriteCertFiles writes a cert and key with the permissions the loaders expect.
func WriteCertFiles(t *testing.T, certPath, keyPath string, certPEM, keyPEM []byte) {
	t.Helper()

	if err := os.WriteFile(certPath, certPEM, 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(keyPath, keyPEM, 0400); err != nil {
		t.Fatal(err)
	}
}

// WriteTransportCerts writes caPEM to dir with a certificate and key it signed, as a transport config loads them.
func WriteTransportCerts(t *testing.T, dir string, caPEM []byte, caKey crypto.Signer) (caPath, certPath, keyPath string) {
	t.Helper()

	certPEM, keyPEM := NewLeaf(t, "test", ParseCert(t, caPEM), caKey, time.Now().Add(-time.Minute), time.Now().Add(time.Hour))
	caPath = filepath.Join(dir, "daosCA.crt")
	if err := os.WriteFile(caPath, caPEM, 0644); err != nil {
		t.Fatal(err)
	}
	certPath, keyPath = filepath.Join(dir, "test.crt"), filepath.Join(dir, "test.key")
	WriteCertFiles(t, certPath, keyPath, certPEM, keyPEM)
	return caPath, certPath, keyPath
}

// WriteCAFiles writes a self-signed CA as test_ca.{crt,key} in dir.
func WriteCAFiles(t *testing.T, dir string) (certPath, keyPath string) {
	t.Helper()

	certPEM, key := NewCA(t, "Test CA", nil, nil)
	keyPEM := KeyPEM(t, key)
	certPath = filepath.Join(dir, "test_ca.crt")
	keyPath = filepath.Join(dir, "test_ca.key")
	WriteCertFiles(t, certPath, keyPath, certPEM, keyPEM)
	return certPath, keyPath
}

// WatermarksJSON encodes watermarks as the pool property stores them.
func WatermarksJSON(t *testing.T, watermarks map[string]time.Time) []byte {
	t.Helper()

	raw := make(map[string]string, len(watermarks))
	for cn, ts := range watermarks {
		raw[cn] = ts.UTC().Format(time.RFC3339)
	}
	out, err := json.Marshal(raw)
	if err != nil {
		t.Fatal(err)
	}
	return out
}

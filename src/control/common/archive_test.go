//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package common

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"io"
	"os"
	"path/filepath"
	"testing"
)

func TestFolderCompress(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "log"), []byte("data"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("log", filepath.Join(dir, "link")); err != nil {
		t.Fatal(err)
	}

	var buf bytes.Buffer
	if err := FolderCompress(dir, &buf); err != nil {
		t.Fatal(err)
	}
	gz, err := gzip.NewReader(&buf)
	if err != nil {
		t.Fatal(err)
	}
	defer gz.Close()
	reader := tar.NewReader(gz)
	foundLink := false
	for {
		header, err := reader.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if filepath.Base(header.Name) == "link" {
			foundLink = true
			if header.Typeflag != tar.TypeSymlink || header.Linkname != "log" {
				t.Fatalf("unexpected symlink header: %+v", header)
			}
		}
	}
	if !foundLink {
		t.Fatal("symlink not found in archive")
	}

	if err := FolderCompress(filepath.Join(dir, "missing"), io.Discard); err == nil {
		t.Fatal("expected an error for a missing source")
	}
}

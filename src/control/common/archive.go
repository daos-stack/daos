//
// (C) Copyright 2022-2023 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package common

import (
	"archive/tar"
	"compress/gzip"
	"io"
	"os"
	"path/filepath"
)

// Archive and create the *tar.gz of the given folder.
func FolderCompress(src string, buf io.Writer) error {
	gzipWriter := gzip.NewWriter(buf)
	tarWriter := tar.NewWriter(gzipWriter)

	// Loop thorough the folder
	err := filepath.Walk(src, func(file string, fi os.FileInfo, err error) error {
		if err != nil {
			return err
		}

		link := ""
		if fi.Mode()&os.ModeSymlink != 0 {
			link, err = os.Readlink(file)
			if err != nil {
				return err
			}
		}
		// generate tar File header
		header, err := tar.FileInfoHeader(fi, link)
		if err != nil {
			return err
		}

		// Convert filepath / to slash
		header.Name = filepath.ToSlash(file)

		// write the tar header
		if err := tarWriter.WriteHeader(header); err != nil {
			return err
		}

		// Write regular file content.
		if fi.Mode().IsRegular() {
			data, err := os.Open(file)
			if err != nil {
				return err
			}
			_, err = io.Copy(tarWriter, data)
			closeErr := data.Close()
			if err != nil {
				return err
			}
			if closeErr != nil {
				return closeErr
			}
		}
		return nil
	})
	if err != nil {
		return err
	}

	// Create the tar
	if err := tarWriter.Close(); err != nil {
		return err
	}

	// Create the gzip
	if err := gzipWriter.Close(); err != nil {
		return err
	}

	return nil
}

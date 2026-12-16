//
// (C) Copyright 2019-2021 Intel Corporation.
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/pkg/errors"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/credentials/insecure"
)

func GetServerTransportCredentials(log logging.Logger, cfg *TransportConfig) (credentials.TransportCredentials, error) {
	if cfg == nil {
		return nil, errors.New("nil TransportConfig")
	}

	if cfg.tlsKeypair == nil || cfg.caPool == nil {
		err := cfg.PreLoadCertData()
		if err != nil {
			return nil, err
		}
	}

	creds := credentials.NewTLS(serverTLSConfig(log, cfg))
	return creds, nil
}

func GetClientTransportCredentials(log logging.Logger, cfg *TransportConfig) (credentials.TransportCredentials, error) {
	if cfg == nil {
		return nil, errors.New("nil TransportConfig")
	}

	if cfg.tlsKeypair == nil || cfg.caPool == nil {
		err := cfg.PreLoadCertData()
		if err != nil {
			return nil, err
		}
	}

	creds := credentials.NewTLS(clientTLSConfig(log, cfg))
	return creds, nil
}

func ServerOptionForTransportConfig(log logging.Logger, cfg *TransportConfig) (grpc.ServerOption, error) {
	if cfg == nil {
		return nil, errors.New("nil TransportConfig")
	}

	if cfg.AllowInsecure {
		return grpc.Creds(nil), nil
	}

	creds, err := GetServerTransportCredentials(log, cfg)
	if err != nil {
		return nil, err
	}

	return grpc.Creds(creds), nil
}

func DialOptionForTransportConfig(log logging.Logger, cfg *TransportConfig) (grpc.DialOption, error) {
	if cfg == nil {
		return nil, errors.New("nil TransportConfig")
	}

	if cfg.AllowInsecure {
		return grpc.WithTransportCredentials(insecure.NewCredentials()), nil
	}

	if cfg.ServerName == "" {
		return nil, errors.New("No ServerName set in TransportConfig")
	}

	creds, err := GetClientTransportCredentials(log, cfg)
	if err != nil {
		return nil, err
	}

	return grpc.WithTransportCredentials(creds), nil
}

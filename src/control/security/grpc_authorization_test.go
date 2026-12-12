//
// (C) Copyright 2019-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package security

import (
	"fmt"
	"reflect"
	"slices"
	"strings"
	"testing"

	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/build"
	ctlpb "github.com/daos-stack/daos/src/control/common/proto/ctl"
	mgmtpb "github.com/daos-stack/daos/src/control/common/proto/mgmt"
	"github.com/daos-stack/daos/src/control/common/test"
)

func TestSecurity_CommonNameToComponent(t *testing.T) {
	testCases := []struct {
		testname   string
		commonname string
		expected   Component
	}{
		{"AdminCN", "admin", ComponentAdmin},
		{"AdminPrefix", "administrator", ComponentUndefined},
		{"AgentCN", "agent", ComponentAgent},
		{"ServerCN", "server", ComponentServer},
		{"UnknownCN", "knownbadvalue", ComponentUndefined},
	}

	for _, tc := range testCases {
		t.Run(tc.testname, func(t *testing.T) {
			comp := CommonNameToComponent(tc.commonname)
			if comp != tc.expected {
				t.Errorf("result %s; expected %s", comp.String(), tc.expected.String())
			}
		})
	}
}

func TestSecurity_ComponentHasAccess(t *testing.T) {
	allComponents := []Component{ComponentUndefined, ComponentAdmin, ComponentAgent, ComponentServer}
	testCases := map[string][]Component{
		"/ctl.CtlSvc/StorageScan":                {ComponentAdmin},
		"/ctl.CtlSvc/StorageFormat":              {ComponentAdmin},
		"/ctl.CtlSvc/StorageNvmeRebind":          {ComponentAdmin},
		"/ctl.CtlSvc/StorageNvmeAddDevice":       {ComponentAdmin},
		"/ctl.CtlSvc/NetworkScan":                {ComponentAdmin},
		"/ctl.CtlSvc/CollectLog":                 {ComponentAdmin},
		"/ctl.CtlSvc/SmdQuery":                   {ComponentAdmin},
		"/ctl.CtlSvc/SmdManage":                  {ComponentAdmin},
		"/ctl.CtlSvc/SetEngineLogMasks":          {ComponentAdmin},
		"/ctl.CtlSvc/PrepShutdownRanks":          {ComponentServer},
		"/ctl.CtlSvc/StopRanks":                  {ComponentServer},
		"/ctl.CtlSvc/ResetFormatRanks":           {ComponentServer},
		"/ctl.CtlSvc/StartRanks":                 {ComponentServer},
		"/ctl.CtlSvc/StartEngines":               {ComponentServer},
		"/ctl.CtlSvc/CheckEngineRepair":          {ComponentServer},
		"/mgmt.MgmtSvc/Join":                     {ComponentServer},
		"/mgmt.MgmtSvc/EnginePreflight":          {ComponentServer},
		"/mgmt.MgmtSvc/ClusterEvent":             {ComponentServer},
		"/mgmt.MgmtSvc/LeaderQuery":              {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemQuery":              {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/SystemStop":               {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemErase":              {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/SystemStart":              {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemInitialize":         {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemExtend":             {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemExclude":            {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemDrain":              {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemRebuildManage":      {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemSelfHealEval":       {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolCreate":               {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolDestroy":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolQuery":                {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolQueryTarget":          {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolSetProp":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolGetProp":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolGetCA":                {ComponentAdmin, ComponentAgent},
		"/mgmt.MgmtSvc/PoolAddCA":                {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolRemoveCA":             {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolGetCertWatermarks":    {ComponentAdmin, ComponentAgent},
		"/mgmt.MgmtSvc/PoolRevokeClient":         {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolGetACL":               {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolOverwriteACL":         {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolUpdateACL":            {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolDeleteACL":            {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolExclude":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolDrain":                {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/PoolReintegrate":          {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/PoolReintegrateRanks":     {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/PoolDiscard":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolDiscardQuery":         {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolEvict":                {ComponentAdmin, ComponentAgent},
		"/mgmt.MgmtSvc/PoolExtend":               {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolUpgrade":              {ComponentAdmin},
		"/mgmt.MgmtSvc/PoolRebuildStart":         {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/PoolRebuildStop":          {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/PoolSelfHealEval":         {ComponentAdmin, ComponentServer},
		"/mgmt.MgmtSvc/GetAttachInfo":            {ComponentAdmin, ComponentAgent},
		"/mgmt.MgmtSvc/ListPools":                {ComponentAdmin},
		"/mgmt.MgmtSvc/ListContainers":           {ComponentAdmin},
		"/mgmt.MgmtSvc/ContSetOwner":             {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCleanup":            {ComponentAdmin, ComponentAgent},
		"/mgmt.MgmtSvc/SystemCheckEnable":        {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckDisable":       {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckStart":         {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckStop":          {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckQuery":         {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckSetPolicy":     {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckGetPolicy":     {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckRepair":        {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemCheckEngineReport":  {ComponentServer},
		"/mgmt.MgmtSvc/SystemCheckRegPool":       {ComponentServer},
		"/mgmt.MgmtSvc/SystemCheckDeregPool":     {ComponentServer},
		"/mgmt.MgmtSvc/CheckLeaderDrpc":          {ComponentServer},
		"/mgmt.MgmtSvc/FaultInjectReport":        {ComponentAdmin},
		"/mgmt.MgmtSvc/FaultInjectPoolFault":     {ComponentAdmin},
		"/mgmt.MgmtSvc/FaultInjectMgmtPoolFault": {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemSetAttr":            {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemGetAttr":            {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemSetProp":            {ComponentAdmin},
		"/mgmt.MgmtSvc/SystemGetProp":            {ComponentAdmin, ComponentServer},
		"/RaftTransport/AppendEntries":           {ComponentServer},
		"/RaftTransport/AppendEntriesPipeline":   {ComponentServer},
		"/RaftTransport/RequestVote":             {ComponentServer},
		"/RaftTransport/TimeoutNow":              {ComponentServer},
		"/RaftTransport/InstallSnapshot":         {ComponentServer},
	}

	var missing []string
	for method := range methodAuthorizations {
		if _, found := testCases[method]; !found {
			missing = append(missing, method)
		}
	}
	if len(missing) > 0 {
		t.Fatalf("%s is missing test cases for the following methods:\n%s", t.Name(), strings.Join(missing, "\n"))
	}

	var invalid []string
	for testMethod := range testCases {
		if _, found := methodAuthorizations[testMethod]; !found {
			invalid = append(invalid, testMethod)
		}
	}
	if len(invalid) > 0 {
		t.Fatalf("%s has test cases for the following methods that are not in methodAuthorizations:\n%s", t.Name(), strings.Join(invalid, "\n"))
	}

	for method, correctComponents := range testCases {
		methodName := strings.SplitAfterN(method, "/", 3)[2]
		t.Run(methodName, func(t *testing.T) {
			for _, comp := range allComponents {
				if slices.Contains(correctComponents, comp) {
					test.AssertTrue(t, comp.HasAccess(method), fmt.Sprintf("%s should have access to %s but does not", comp, methodName))
				} else {
					test.AssertFalse(t, comp.HasAccess(method), fmt.Sprintf("%s should not have access to %s but does", comp, methodName))
				}
			}
		})
	}
}

func TestSecurity_AllRpcsAreAuthorized(t *testing.T) {
	for name, tc := range map[string]struct {
		service any
		prefix  string
	}{
		"mgmt rpcs": {
			service: (*mgmtpb.MgmtSvcServer)(nil),
			prefix:  "/mgmt.MgmtSvc/",
		},
		"ctl rpcs": {
			service: (*ctlpb.CtlSvcServer)(nil),
			prefix:  "/ctl.CtlSvc/",
		},
	} {
		t.Run(name, func(t *testing.T) {
			svcType := reflect.TypeOf(tc.service).Elem()

			var rpcNames []string
			for i := 0; i < svcType.NumMethod(); i++ {
				if strings.HasPrefix(svcType.Method(i).Name, "mustEmbedUnimplemented") {
					continue
				}
				fullName := tc.prefix + svcType.Method(i).Name
				rpcNames = append(rpcNames, fullName)
			}

			var missing []string
			for _, rpcName := range rpcNames {
				if _, ok := methodAuthorizations[rpcName]; !ok {
					missing = append(missing, rpcName)
				}
			}

			if len(missing) > 0 {
				t.Fatalf("unauthorized RPCs (add to methodAuthorizations):\n%s", strings.Join(missing, "\n"))
			}
		})
	}
}

func TestSecurity_AuthorizedRpcsAreValid(t *testing.T) {
	for name, tc := range map[string]struct {
		service any
		prefix  string
	}{
		"mgmt rpcs": {
			service: (*mgmtpb.MgmtSvcServer)(nil),
			prefix:  "/mgmt.MgmtSvc/",
		},
		"ctl rpcs": {
			service: (*ctlpb.CtlSvcServer)(nil),
			prefix:  "/ctl.CtlSvc/",
		},
	} {
		t.Run(name, func(t *testing.T) {
			svcType := reflect.TypeOf(tc.service).Elem()

			rpcNames := make(map[string]struct{})
			for i := 0; i < svcType.NumMethod(); i++ {
				fullName := tc.prefix + svcType.Method(i).Name
				rpcNames[fullName] = struct{}{}
			}

			var invalid []string
			for registeredName := range methodAuthorizations {
				if !strings.HasPrefix(registeredName, tc.prefix) {
					continue
				}
				if _, ok := rpcNames[registeredName]; !ok {
					invalid = append(invalid, registeredName)
				}
			}

			if len(invalid) > 0 {
				t.Fatalf("authorized RPCs without server methods (remove from methodAuthorizations):\n%s", strings.Join(invalid, "\n"))
			}
		})
	}
}

func TestSecurity_MethodToCompnent(t *testing.T) {
	for name, tc := range map[string]struct {
		method  string
		authMap map[string][]Component
		expComp build.Component
		expErr  error
	}{
		"method maps to an unknown component": {
			method: "/unknown",
			expErr: errors.New("does not map"),
		},
		"method maps to 0 components": {
			method: "/zero",
			authMap: map[string][]Component{
				"/zero": nil,
			},
			expErr: errors.New("does not map"),
		},
		"method maps to 2 components": {
			method: "/two",
			authMap: map[string][]Component{
				"/two": {ComponentAdmin, ComponentAgent},
			},
			expErr: errors.New("multiple authorized"),
		},
		"method maps to 1 component": {
			method: "/one",
			authMap: map[string][]Component{
				"/one": {ComponentServer},
			},
			expComp: build.ComponentServer,
		},
	} {
		t.Run(name, func(t *testing.T) {
			var gotComp build.Component
			var gotErr error

			if tc.authMap != nil {
				gotComp, gotErr = methodToComponent(tc.method, tc.authMap)
			} else {
				gotComp, gotErr = MethodToComponent(tc.method)
			}

			test.CmpErr(t, tc.expErr, gotErr)
			if tc.expErr != nil {
				return
			}

			test.AssertEqual(t, tc.expComp, gotComp, "unexpected component")
		})
	}
}

#!/bin/bash
#
#  Copyright 2020-2024 Intel Corporation.
#  Copyright 2025-2026 Hewlett Packard Enterprise Development LP
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
set -eux

if [ -z "$TEST_TAG" ]; then
    echo "TEST_TAG must be set"
    exit 1
fi

test_tag="$TEST_TAG"

: "${NODELIST:=localhost}"
: "${TEST_RPMS:=false}"
: "${STAGE_NAME:=unknown}"
# Run the tests detached from this agent; see ci/functional/test_detached.sh
: "${FTEST_DETACH:=false}"

def_node_count="$(nodeset -c "$NODELIST")"
: "${NODE_COUNT:=$def_node_count}"

tnodes=$(echo "$NODELIST" | cut -d ',' -f 1-"$NODE_COUNT")
first_node=${NODELIST%%,*}

hardware_ok=false

cluster_reboot () {
    if [ -z "$tnodes" ]; then
        echo "ERROR: cluster_reboot called without reboot targets"
        return 1
    fi

    if [ "$tnodes" = "localhost" ]; then
        echo "WARNING: localhost is the only reboot target; skipping reboot"
        return 0
    fi

    # shellcheck disable=SC2029,SC2089
    clush -B -S -o '-i ci_key' -l root -w "$tnodes" reboot || true

    # shellcheck disable=SC2029,SC2089
    poll_cmd=( clush -B -S -o "-i ci_key" -l root -w "$tnodes" )
    poll_cmd+=( cat /etc/os-release )
    # 20 minutes, HPE systems may take more than 15 minutes.
    reboot_timeout=1200
    retry_wait=10 # seconds
    timeout=$((SECONDS + reboot_timeout))
    while [ "$SECONDS" -lt "$timeout" ]; do
      if "${poll_cmd[@]}"; then
        return 0
      fi
      sleep ${retry_wait}
    done
    return 1
}

test_cluster() {
    # Test that all nodes in the cluster are healthy
    clush -B -S -o '-i ci_key' -l root -w "${tnodes}"   \
        "OPERATIONS_EMAIL=${OPERATIONS_EMAIL:-}         \
        FIRST_NODE=${first_node}                        \
        TEST_RPMS=${TEST_RPMS}                          \
        NODELIST=${tnodes}                              \
        BUILD_URL=\"${BUILD_URL:-Unknown in GHA}\"      \
        STAGE_NAME=\"${STAGE_NAME}\"                    \
        JENKINS_URL=\"${JENKINS_URL:-}\"                \
        DAOS_DEVOPS_EMAIL=\"${DAOS_DEVOPS_EMAIL:-}\"    \
        DAOS_INFINIBAND=${DAOS_INFINIBAND:-}            \
        DAOS_NVME=${DAOS_NVME:-}                        \
        DAOS_PMEM=${DAOS_PMEM:-}                        \
        $(cat ci/functional/test_main_prep_node.sh)"
}

for attempt in 1 2 3; do
    if clush -B -S -o '-i ci_key' -l root -w "${first_node}" \
        "NODELIST=${NODELIST} $(cat ci/functional/setup_nfs.sh)"; then
        break
    else
        rc=$?
    fi
    if [ "$attempt" -eq 3 ]; then
        echo "ERROR: NFS setup failed after $attempt attempts (exit code: $rc)" >&2
        exit "$rc"
    fi
    echo "NFS setup attempt $attempt failed (exit code: $rc), retrying in 5s..."
    sleep 5
done

if ! test_cluster; then
    # Sometimes a cluster reboot will fix the issue so try it once.
    if cluster_reboot; then
        if test_cluster; then
            hardware_ok=true
        else
            echo "Hardware test failed again after reboot"
        fi
    else
        echo "Cluster reboot failed"
    fi
else
    hardware_ok=true
fi

# collect the _results.xml files from test_main_prep_nodes before they
# may be deleted by pre-test cleanup.
# Cannot use a wildcard for collection as that just ends up
# with a wild card in the collected filename which just makes
# things more confusing.
rm -f ./hardware_prep_node_results.xml.* ./hardware_prep_node_*_results.xml
clush -o '-i ci_key' -l root -w "$tnodes" \
      --rcopy hardware_prep_node_results.xml
# This results in file names with the node name as the suffix.

# this is being mis-flagged as SC2026 where shellcheck.net is OK with it
# shellcheck disable=SC2026
trap 'clush -B -S -o "-i ci_key" -l root -w "${tnodes}" '\
'"set -x; umount /mnt/share"' EXIT

# Setup the Jenkins build artifacts directory before running the tests to ensure
# there is enough disk space to report the results.
# Even though STAGE_NAME forced to be set, shellcheck wants this syntax.
mkdir -p "${STAGE_NAME:?ERROR: STAGE_NAME is not defined}/"
stage_dir="${STAGE_NAME:?ERROR: STAGE_NAME is not defined}/"

find "$stage_dir" -mindepth 1 -maxdepth 2 \
    ! -wholename "*/framework/*.xml" \
    ! -name "framework" \
    -exec rm -rf {} +
# The framework directory holds JUnit results from the post-provisioning script
# and must be preserved when the workspace is reused across stages.

# set DAOS_TARGET_OVERSUBSCRIBE env here
export DAOS_TARGET_OVERSUBSCRIBE=1
rm -rf install/lib/daos/TESTING/ftest/avocado ./*_results.xml

mkdir -p install/lib/daos/TESTING/ftest/avocado/job-results

# Now rename the previously collected hardware test data for Jenkins
# to use them for Junit processing.
rename_prep_results() {
    mkdir -p "${STAGE_NAME}/hardware_prep/"
    for node in ${tnodes//,/ }; do
        old_name="./hardware_prep_node_results.xml.$node"
        new_name="${STAGE_NAME}/hardware_prep/${node}/results.xml"
        if [ -e "$old_name" ]; then
            mkdir -p "${STAGE_NAME}/hardware_prep/${node}"
            mv "$old_name" "$new_name"
        fi
    done
}

rm -rf ftest_detached

if "$hardware_ok"; then
    if "$TEST_RPMS"; then
        if "$FTEST_DETACH"; then
            rename_prep_results
            FIRST_NODE="$first_node"                  \
            TNODES="$tnodes"                          \
            TEST_TAG="$test_tag"                      \
            FTEST_ARG="${FTEST_ARG:-}"                \
            WITH_VALGRIND="${WITH_VALGRIND:-}"        \
            DAOS_HTTPS_PROXY="${DAOS_HTTPS_PROXY:-}"  \
            DAOS_NO_PROXY="${DAOS_NO_PROXY:-}"        \
                ci/functional/test_detached.sh launch
            # test_detached.sh unmounts /mnt/share once the tests finish.
            trap - EXIT
            exit 0
        fi
        # shellcheck disable=SC2029
        ssh -i ci_key -l jenkins "${first_node}"      \
          "TEST_TAG=\"$test_tag\"                     \
           TNODES=\"$tnodes\"                         \
           FTEST_ARG=\"${FTEST_ARG:-}\"               \
           WITH_VALGRIND=\"${WITH_VALGRIND:-}\"       \
           STAGE_NAME=\"${STAGE_NAME}\"               \
           DAOS_HTTPS_PROXY=\"${DAOS_HTTPS_PROXY:-}\" \
           DAOS_NO_PROXY=\"${DAOS_NO_PROXY:-}\"       \
           REPO_FILE_URL=\"${REPO_FILE_URL:-}\"       \
           $(cat ci/functional/test_main_node.sh)"
    else
        ./ftest.sh "$test_tag" "$tnodes" "${FTEST_ARG:-}"
    fi
fi

rename_prep_results

"$hardware_ok"

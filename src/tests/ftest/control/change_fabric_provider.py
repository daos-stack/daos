"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import os

from exception_utils import CommandFailure
from ior_test_base import IorTestBase
from util.network_utils import SUPPORTED_PROVIDERS, get_common_provider


class ChangeFabricProvider(IorTestBase):
    """
    Test class for changing the fabric provider without reformatting storage feature

    :avocado: recursive
    """

    def _get_ras_event_count(self, provider):
        """Scan DAOS control logs for RAS event triggered by a provider change.
        There should be one event for each engine for each RAS event.

        Args:
            provider (str): the provider to search for in control logs

        Returns:
            int: number of RAS events due to provider change
        """

        self.log_step("Scanning DAOS control logs for RAS events from changing fabric provider")

        count = 0
        txt = f"URI to {provider}".replace('+', '\\+')
        result = self.server_managers[0].search_control_logs(txt)
        for data in result.output:
            if data.stdout:
                for _ in data.stdout:
                    count += 1
            else:
                self.log.info("No RAS event found")

        return count

    def _get_engines_using_provider_count(self, provider):
        """Parse the output of 'dmg system query' and count the number of
        engines using the specified provider.

        Args:
            provider (str): provider name to search for in 'dmg system query' output

        Returns:
            int: number of engines using input provider
        """
        count = 0
        system_query = self.server_managers[0].dmg.system_query()

        for member in system_query["response"]["members"]:
            # member['fabric_uri'] looks like ofi+tcp://192.168.64.9:31317
            if provider == member['fabric_uri'].split(':')[0]:
                count += 1

        return count

    def _get_new_provider(self, current_provider):
        """Get a supported provider that differs from the active provider.

        Args:
            current_provider (str): configured provider

        Returns:
            str: selected alternative provider or None if none found
        """
        # Get all supported providers for the interface in use
        self.log_step("Choose a new provider")

        first_interface = self.test_env.interface.split(",", maxsplit=1)[0]
        providers = get_common_provider(
            self.log, self.host_info.all_hosts, first_interface)

        # Find a different provider than the input provider
        alternate_providers = (
            set(SUPPORTED_PROVIDERS)
            .intersection(providers)
            .difference(set([current_provider]))
        )

        if not alternate_providers:
            self.fail(f"No alternative provider found; available: {providers}, "
                      f"current: {current_provider}")

        # Return a random provider
        return self.random.choice(list(alternate_providers))

    def _update_server_yaml(self, provider):
        """Update the provider in the server yaml file.

        Args:
            provider (str): provider to set in server yaml
        """
        # Update the provider and write a new server YAML file.
        self.log_step(f"Generate server configuration file with provider {provider}")

        self.server_managers[0].manager.job.yaml.provider.value = provider
        generated_yaml = self.server_managers[0].manager.job.yaml.get_yaml_data()
        self.server_managers[0].manager.job.create_yaml_file(yaml_data=generated_yaml)

    def _restart_servers_and_agents(self, provider):
        """Restart servers and agents.

        Args:
            provider (str): provider label for log messages
        """
        self.log_step(f"Restart DAOS server with provider {provider}")
        self.restart_servers()

        self.log_step(f"Restart DAOS agents with provider {provider}")
        self.start_agent_managers()

    def _ior_write(self, intercept, provider):
        """Write a file using IOR

        Args:
            intercept (str): intercept method to use or None
            provider (str): provider label for log messages
        """
        self.log_step(f"IOR write with provider {provider}")

        try:
            self.run_ior_with_pool(intercept=intercept, fail_on_warning=False)
        except CommandFailure as error:
            self.fail(f"IOR write failed: {str(error)}")

        self.log.info("IOR write completed successfully with provider %s", provider)

    def _ior_read(self, intercept, provider, ior_read_flags):
        """Read an existing file using IOR

        Args:
            intercept (str): intercept method to use or None
            provider (str): provider label for log messages
            ior_read_flags (str): IOR command line parameters
        """
        self.log_step(f"Run IOR read test with provider {provider}")

        try:
            self.ior_cmd.flags.update(ior_read_flags)
            self.run_ior_with_pool(intercept=intercept, create_pool=False, create_cont=False)
        except CommandFailure as error:
            self.fail(f"IOR read failed: {str(error)}")

        self.log.info("IOR read completed successfully with provider %s", provider)

    def test_change_fabric_provider(self):
        """

        Test Description:
            Verify that the fabric provider can be changed without
            reformatting the storage by reading from an existing
            file after the fabric provider is changed.

        Use case:

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=control
        :avocado: tags=ChangeFabricProvider,test_change_fabric_provider
        """
        ior_read_flags = self.params.get("read_flags", "/run/ior/*")
        intercept = os.path.join(self.prefix, 'lib64', 'libpil4dfs.so')

        # Get a supported provider different from the active provider
        original_provider = self.server_managers[0].manager.job.yaml.get_value('provider')
        new_provider = self._get_new_provider(original_provider)

        self.log.info("Change provider from %s to %s", original_provider, new_provider)

        # Write to a file using IOR
        self._ior_write(intercept, original_provider)

        # Stop the DAOS system and all agents
        self.log_step("Stop the DAOS system and all agents")
        self.server_managers[0].dmg.system_stop(force=True)
        self.stop_agents()

        # Update the provider and write a new server YAML file.
        self._update_server_yaml(new_provider)

        # Restart the DAOS servers and agents with the new config.
        self._restart_servers_and_agents(new_provider)

        # Look for the new provider in the 'dmg system query' output
        self.log_step("Verify all engines are using the new provider")

        engines_using_provider = self._get_engines_using_provider_count(new_provider)

        if engines_using_provider != self.server_managers[0].engines:
            self.fail(f"Some DAOS engines not using provider {new_provider}: "
                      f"want {self.server_managers[0].engines} found {engines_using_provider}")

        self.log.info("All DAOS engines are using provider %s", new_provider)

        # Check changing provider caused a RAS event
        event_count = self._get_ras_event_count(new_provider)
        if self.server_managers[0].engines != event_count:
            self.fail(f"Only {event_count} RAS events found for provider change.")

        self.log.info("Provider change triggered a RAS event for all DAOS engines.")

        # Read file with IOR to verify system works with new provider
        self._ior_read(intercept, new_provider, ior_read_flags)

    def test_change_fabric_provider_and_revert(self):
        """

        Test Description:
            Verify fabric provider change without storage reformat
            and revert back to the original provider.

        Use case:

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=control
        :avocado: tags=ChangeFabricProvider,test_change_fabric_provider_and_revert
        """
        ior_read_flags = self.params.get("read_flags", "/run/ior/*")
        intercept = os.path.join(self.prefix, 'lib64', 'libpil4dfs.so')

        # Get a supported provider different from the active provider
        original_provider = self.server_managers[0].manager.job.yaml.get_value('provider')
        new_provider = self._get_new_provider(original_provider)

        self.log.info("Change provider from %s to %s", original_provider, new_provider)

        # Write to a file using IOR with the original provider
        self._ior_write(intercept, original_provider)

        # Stop the DAOS system and all agents
        self.log_step("Stop the DAOS system and all agents")
        self.server_managers[0].dmg.system_stop(force=True)
        self.stop_agents()

        # Update the provider and write a new server YAML file.
        self._update_server_yaml(new_provider)

        # Restart the DAOS servers and agents with the new config.
        self._restart_servers_and_agents(new_provider)

        # Look for the new provider in the 'dmg system query' output
        self.log_step(f"Verify all DAOS engines are using the new provider {new_provider}")

        engines_using_provider = self._get_engines_using_provider_count(new_provider)

        if engines_using_provider != self.server_managers[0].engines:
            self.fail(f"Some DAOS engines not using provider {new_provider}: "
                      f"want {self.server_managers[0].engines} found {engines_using_provider}")

        self.log.info("All DAOS engines using provider %s", new_provider)

        # Check for change provider triggered RAS event
        event_count = self._get_ras_event_count(new_provider)
        if self.server_managers[0].engines != event_count:
            self.fail(f"Only {event_count} RAS events found for first provider change.")

        self.log.info("Provider change RAS event in DAOS control log for all engines.")

        # Read file with IOR to verify system works with new provider
        self._ior_read(intercept, new_provider, ior_read_flags)

        # Change the provider back to the original and verify the switch back works
        self.log_step(f"Restoring original provider: {original_provider}")

        # Stop DAOS system and all agents again
        self.server_managers[0].dmg.system_stop(force=True)
        self.stop_agents()

        # Update the server YAML file with the original provider
        self._update_server_yaml(original_provider)

        # Restart the DAOS servers and agents with the new config.
        self._restart_servers_and_agents(original_provider)

        # Look for the original provider in the 'dmg system query' output
        self.log_step("Verify servers are using the original provider")

        engines_using_provider = self._get_engines_using_provider_count(original_provider)

        if engines_using_provider != self.server_managers[0].engines:
            self.fail(f"Some DAOS engines not using provider {original_provider}: "
                      f"want {self.server_managers[0].engines} found {engines_using_provider}")

        self.log.info("All DAOS engines using provider %s", original_provider)

        # Check for change provider RAS event in DAOS control log.
        # There should be 2 * number of engines for both provider changes
        event_count = self._get_ras_event_count(original_provider)
        if event_count != 2 * self.server_managers[0].engines:
            self.fail(f"Only {event_count} RAS events found for both provider changes.")

        self.log.info("Provider change RAS events in DAOS control log for all engines.")

        # Read file with IOR to verify system works with original provider
        self._ior_read(intercept, original_provider, ior_read_flags)

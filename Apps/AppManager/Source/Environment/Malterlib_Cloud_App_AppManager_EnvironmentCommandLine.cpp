// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/CommandLine/TableRenderer>
#include <Mib/Encoding/JsonShortcuts>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMWindowHost.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		auto fg_NameOption()
		{
			return "Name"_o=
				{
					"Names"_o= _o["--name"]
					, "Type"_o= ""
					, "Description"_o= "Unique name of the environment."
				}
			;
		}

		auto fg_ParentApplicationOption()
		{
			return "ParentApplication?"_o=
				{
					"Names"_o= _o["--parent-application"]
					, "Type"_o= ""
					, "Default"_o= ""
					, "Description"_o= "Keep environment storage and VM image bundles under this application.\n"
					"On Linux, encryption protects the storage under an encrypted parent. Open that storage before an explicit start."
				}
			;
		}

		auto fg_VMCPUCountOption()
		{
			return "VMCPUCount?"_o=
				{
					"Names"_o= _o["--vm-cpu-count"]
					, "Type"_o= 0
					, "Default"_o= 0
					, "Description"_o= "Virtual CPUs for the VM. Use 0 for the backend default."
				}
			;
		}

		auto fg_VMMemoryOption()
		{
			return "VMMemoryMB?"_o=
				{
					"Names"_o= _o["--vm-memory"]
					, "Type"_o= 0
					, "Default"_o= 0
					, "Description"_o= "VM memory in MiB. Use 0 for the backend default."
				}
			;
		}
	}

	void CAppManagerActor::fp_BuildCommandLine_EnvironmentSettings(CDistributedAppCommandLineSpecification::CSection &o_Section)
	{
		auto SettingsOption_AgentApplication = "AgentApplication?"_o=
			{
				"Names"_o= _o["--agent-application"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Application that supplies the AppManager agent executable.\n"
				"When empty, container and VM environments default to the SelfUpdate.<Platform> application\n"
				"matching the guest platform, and local environments run the AppManager executable itself.\n"
				"The SelfUpdate.<Platform> name for the host platform resolves to the self update source\n"
				"application when no separate matching distribution is installed.\n"
				"Use --application-enable-self-update with --agent-platforms to install agent distributions for other platforms."
			}
		;
		auto SettingsOption_AutoStart = "AutoStart?"_o=
			{
				"Names"_o= _o["--auto-start"]
				, "Type"_o= true
				, "Default"_o= true
				, "Description"_o= "Enable automatic startup, subject to storage availability.\n"
				"Use --environment-stop to block automatic starts until an explicit start or restart."
			}
		;
		auto SettingsOption_ContainerRuntime = "ContainerRuntime?"_o=
			{
				"Names"_o= _o["--container-runtime"]
#ifdef DPlatformFamily_macOS
				, "Type"_o= COneOf{"AppleContainer", "Colima"}
				, "Default"_o= "AppleContainer"
#else
				, "Type"_o= COneOf{"Docker"}
				, "Default"_o= "Docker"
#endif
				, "Description"_o= "Container runtime. 'AppleContainer' requires Apple silicon and macOS 26 or later.\n"
				"If AppManager manages the Apple container service as root, restart AppManager after upgrading the tools to load the new service.\n"
				"'Colima' runs Docker containers in a shared VM."
			}
		;
		auto SettingsOption_ContainerImage = "ContainerImage?"_o=
			{
				"Names"_o= _o["--container-image"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Image reference used to create the container."
			}
		;
		auto SettingsOption_ContainerNetwork = "ContainerNetwork?"_o=
			{
				"Names"_o= _o["--container-network"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Network mode for the container.\n"
				"Leave empty to use the runtime's default network, which can be shared by other containers.\n"
				"Host reachability depends on the runtime and network. Use none only on Linux, where the agent connects through a Unix socket.\n"
				"Modes other than bridge, none and default, including named networks, require\n"
				"AppManager/EnvironmentHostAccess permission."
			}
		;
		auto SettingsOption_ContainerExtraMounts = "ContainerExtraMounts?"_o=
			{
				"Names"_o= _o["--container-extra-mounts"]
				, "Type"_o=
				{
					"*"_o= ""
				}
				, "Description"_o= "Bind additional host paths into the container.\n"
				"Map each host path to its destination in the container. Requires AppManager/EnvironmentHostAccess.\n"
				"For Colima, use existing directories accessible to the account running the VM.\n"
				"For example, pass '{\"/opt/Data\": \"/opt/Data\"}'.\n"
			}
		;
		auto SettingsOption_ContainerReadOnly = "ContainerReadOnly?"_o=
			{
				"Names"_o= _o["--container-read-only"]
				, "Type"_o= true
				, "Default"_o= false
				, "Description"_o= "Use a read-only container root filesystem with a writable temporary filesystem at /tmp.\n"
				"Without this option, root filesystem writes go to runtime storage outside --parent-application.\n"
				"Image-declared volumes, writable extra mounts, mounts in extra runtime arguments\n"
				"and runtime logs can write data outside the environment's application storage."
			}
		;
		auto SettingsOption_ContainerExtraArguments = "ContainerExtraArguments?"_o=
			{
				"Names"_o= _o["--container-extra-arguments"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "Extra runtime arguments passed before the container image.\n"
				"Anonymous volumes that they create are deleted when the container is replaced or removed.\n"
				"Requires AppManager/EnvironmentHostAccess."
			}
		;
		auto SettingsOption_OSDependencies = "OSDependencies?"_o=
			{
				"Names"_o= _o["--os-dependencies"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "Additional OS packages to install before launching applications in this environment.\n"
				"The agent also installs dependencies from its own application package, except in read-only containers.\n"
				"Pass a list such as '[\"htop\", \"strace\"]'.\n"
				"Setting a nonempty list for a Local environment requires AppManager/EnvironmentHostAccess. Packages install on the host."
			}
		;
		auto SettingsOption_MemoryLimitMB = "MemoryLimitMB?"_o=
			{
				"Names"_o= _o["--memory-limit"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Container memory limit in MiB. Use 0 to omit the limit and let the runtime choose its default.\n"
				"For Colima, this limit applies to the container inside the shared VM."
			}
		;
		auto SettingsOption_CPULimit = "CPULimit?"_o=
			{
				"Names"_o= _o["--cpu-limit"]
				, "Type"_o= 0.0
				, "Default"_o= 0.0
				, "Description"_o= "Container CPU limit. Use 0 to let the runtime choose its default.\n"
				"The Apple container runtime requires a whole number."
			}
		;
		auto SettingsOption_VMImage = "VMImage?"_o=
			{
				"Names"_o= _o["--vm-image"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Name of the VM image bundle to boot."
			}
		;
		auto SettingsOption_VMBackend = "VMBackend?"_o=
			{
				"Names"_o= _o["--vm-backend"]
#ifdef DPlatformFamily_macOS
				, "Type"_o= COneOf{"MacOSVirtualization", ""}
				, "Default"_o= "MacOSVirtualization"
#else
				, "Type"_o= COneOf{""}
				, "Default"_o= ""
#endif
				, "Description"_o= "Virtualization backend for this VM."
			}
		;
		auto SettingsOption_VMDataDiskGB = "VMDataDiskGB?"_o=
			{
				"Names"_o= _o["--vm-data-disk-size"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Logical capacity in GiB of the persistent application data disk\n"
				"for a VM or Colima environment. AppManager creates a sparse image on first use\n"
				"and keeps its size on later starts. Use 0 for the default of 64 GiB."
			}
		;

		auto fStripDefault = [](auto &&_Template)
			{
				auto Return = _Template;
				Return.m_Value.f_RemoveMember("Default");
				return Return;
			}
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-add"]
					, "Description"_o= "Add a launch environment.\n"
					"Use --launch-environment to assign applications to it. Several applications can share the environment."
					, "Options"_o=
					{
						fg_NameOption()
						, "Type?"_o=
						{
							"Names"_o= _o["--type"]
							, "Type"_o= COneOf{"Local", "Container", "VM"}
							, "Default"_o= "Container"
							, "Description"_o= "The environment type. Local is only meant for tests."
						}
						, SettingsOption_AgentApplication
						, fg_ParentApplicationOption()
						, SettingsOption_AutoStart
						, SettingsOption_ContainerRuntime
						, SettingsOption_ContainerImage
						, SettingsOption_ContainerNetwork
						, SettingsOption_ContainerExtraMounts
						, SettingsOption_ContainerExtraArguments
						, SettingsOption_ContainerReadOnly
						, SettingsOption_OSDependencies
						, SettingsOption_MemoryLimitMB
						, SettingsOption_CPULimit
						, SettingsOption_VMImage
						, SettingsOption_VMBackend
						, fg_VMCPUCountOption()
						, fg_VMMemoryOption()
						, SettingsOption_VMDataDiskGB
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AddEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-change-settings"]
					, "Description"_o= "Change settings for a launch environment."
					, "Options"_o=
					{
						fg_NameOption()
						, fStripDefault(SettingsOption_AgentApplication)
						, fStripDefault(fg_ParentApplicationOption())
						, fStripDefault(SettingsOption_AutoStart)
						, fStripDefault(SettingsOption_ContainerRuntime)
						, fStripDefault(SettingsOption_ContainerImage)
						, fStripDefault(SettingsOption_ContainerNetwork)
						, fStripDefault(SettingsOption_ContainerExtraMounts)
						, fStripDefault(SettingsOption_ContainerExtraArguments)
						, fStripDefault(SettingsOption_ContainerReadOnly)
						, fStripDefault(SettingsOption_OSDependencies)
						, fStripDefault(SettingsOption_MemoryLimitMB)
						, fStripDefault(SettingsOption_CPULimit)
						, fStripDefault(SettingsOption_VMImage)
						, fStripDefault(SettingsOption_VMBackend)
						, fStripDefault(fg_VMCPUCountOption())
						, fStripDefault(fg_VMMemoryOption())
						, fStripDefault(SettingsOption_VMDataDiskGB)
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ChangeEnvironmentSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}

	void CAppManagerActor::fp_BuildCommandLine_EnvironmentOperations(CDistributedAppCommandLineSpecification::CSection &o_Section)
	{
		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-remove"]
					, "Description"_o= "Remove a launch environment.\n"
					"Remove applications assigned to this container or VM before removing the environment.\n"
					"For a Local environment, remove each application or change its launch environment setting."
					, "Options"_o=
					{
						fg_NameOption()
						, "DeleteApplicationData?"_o=
						{
							"Names"_o= _o["--delete-application-data"]
							, "Default"_o= false
							, "Description"_o= "Delete the environment's persistent storage.\n"
							"This also deletes application data left by an earlier environment with the same name, parent and type, and the same runtime for containers.\n"
							"Removing the container also discards its writable layer. AppManager keeps the VM image bundle and guest system disk."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RemoveEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-list"]
					, "Description"_o= "List environments."
					, "Options"_o=
					{
						"Name?"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "Limit the list to this environment."
						}
						, "Verbose?"_o=
						{
							"Names"_o= _o["--verbose"]
							, "Default"_o= false
							, "Description"_o= "Show more details."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnumEnvironments(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-start"]
					, "Description"_o= "Start an environment and clear its manual-stop state."
					, "Options"_o=
					{
						fg_NameOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StartEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-stop"]
					, "Description"_o= "Stop an environment and block automatic starts until an explicit start or restart.\n"
					"AppManager stops its applications before stopping the environment."
					, "Options"_o=
					{
						fg_NameOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StopEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-restart"]
					, "Description"_o= "Stop and start an environment."
					, "Options"_o=
					{
						fg_NameOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RestartEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-pull"]
					, "Description"_o= "Pulls the newest container image for the environment and recreates the container from it.\n"
					"This resets changes made inside the container filesystem, including packages installed by an\n"
					"agent inside it; data in the mounted storage is unaffected. The environment is restarted\n"
					"when it was running. Docker on Linux keeps the replaced image until 'docker image prune' removes it."
					, "Options"_o=
					{
						fg_NameOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_PullEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-bash"]
					, "Description"_o= "Print the runtime command for opening an interactive shell inside the environment's container.\n"
					"Use `sudo ./AppManager --environment-bash --name Name` to print it. Quote arguments containing spaces or shell metacharacters before running it."
					, "Options"_o=
					{
						fg_NameOption()
						, "Shell?"_o=
						{
							"Names"_o= _o["--shell"]
							, "Type"_o= ""
							, "Default"_o= "/bin/bash"
							, "Description"_o= "Shell executable inside the container."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnvironmentBash(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}

#ifdef DPlatformFamily_macOS
	void CAppManagerActor::fp_BuildCommandLine_VirtualMachines(CDistributedAppCommandLineSpecification::CSection &o_Section)
	{
		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-window"]
					, "Description"_o= "Open the display of a VM environment for interactive setup or debugging.\n"
					"The command-line client hosts the VM while this session is open.\n"
					"AppManager stops an existing instance before the client starts the VM.\n"
					"When the session ends, AppManager tries to restart a previously running environment\n"
					"unless it was manually stopped with --environment-stop.\n"
					"A VM that was stopped beforehand normally stays stopped after the session.\n"
					"Close the window to request guest shutdown. Close it again to force the VM to stop."
					, "Options"_o=
					{
						fg_NameOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnvironmentWindow(fg_Move(_Params), fg_Move(_pCommandLine));
				}
				, EDistributedAppCommandFlag_None
				, &fg_HandleEnvironmentWindowRequest
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--vm-settings"]
					, "Description"_o= "Show or change the settings shared by VM environments.\n"
					"Changing a value restarts eligible running VMs. Client-owned VM windows stay open."
					, "Options"_o=
					{
						"Window?"_o=
						{
							"Names"_o= _o["--window"]
							, "Type"_o= true
							, "Description"_o= "Show the guest display in a window for each AppManager-hosted VM.\n"
							"The window opens in AppManager's graphical session. Closing the window\n"
							"hides it while the VM runs. Click the window host application in\n"
							"the Dock to show it again. AppManager starts the VM without a window if there is\n"
							"no graphical session."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_VMSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		o_Section.f_RegisterDirectCommand
			(
				{
					"Names"_o= _o["--vm-window-run"]
					, "Description"_o= "Hosts a virtual machine with a window from a window host configuration.\n"
					"Used internally by the AppManager for VM environments with the window setting."
					, "Options"_o=
					{
						"Config"_o=
						{
							"Names"_o= _o["--config"]
							, "Type"_o= ""
							, "Description"_o= "Path to the window host configuration file."
						}
					}
				}
				, [](CEJsonSorted &&_Params, CDistributedAppCommandLineClient &_CommandLineClient) -> uint32
				{
					return fg_RunVMWindowHost(_Params["Config"].f_String());
				}
			)
		;

		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--colima-settings"]
					, "Description"_o= "Show or change the configured CPU count, memory and disk size for the shared Colima VM.\n"
					"Applying changes can restart active environments. Settings can remain pending until a later start or pull."
					, "Options"_o=
					{
						"CPUCount?"_o=
						{
							"Names"_o= _o["--cpu-count"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Virtual CPUs for the shared Colima VM. Use 0 for the default."
						}
						, "MemoryMB?"_o=
						{
							"Names"_o= _o["--memory"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Memory in MiB for the shared Colima VM. Use 0 for the default."
						}
						, "DiskGB?"_o=
						{
							"Names"_o= _o["--disk-size"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Disk capacity in GiB for the shared Colima VM. You can increase the size.\n"
							"Use 0 for the default when creating the VM or to keep the current size of an existing disk."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ColimaSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}
#endif

	void CAppManagerActor::fp_BuildCommandLine_VMImages(CDistributedAppCommandLineSpecification::CSection &o_Section)
	{
		o_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--vm-image-create"]
					, "Description"_o= "Create a macOS VM image bundle from an IPSW restore image.\n"
					"AppManager creates the bundle under .VMImages in its root directory or under the selected --parent-application.\n"
					"Select the bundle in an environment with --vm-image.\n"
					"Here --vm-cpu-count and --vm-memory apply during macOS installation. Set them separately on the environment.\n"
					"Only supported on Apple silicon macOS hosts."
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Name of the image, which VM environments take with --vm-image."
						}
						, fg_ParentApplicationOption()
						, "RestoreImage"_o=
						{
							"Names"_o= _o["--restore-image"]
							, "Type"_o= ""
							, "Description"_o= "Path to the macOS IPSW restore image to install from."
						}
						, fg_VMCPUCountOption()
						, fg_VMMemoryOption()
						, "DiskSizeGB?"_o=
						{
							"Names"_o= _o["--disk-size"]
							, "Type"_o= 0
							, "Default"_o= 0
							, "Description"_o= "Size of the guest disk image in GiB. Set to 0 to use the default."
						}
						, "ProvisionUsername?"_o=
						{
							"Names"_o= _o["--provision-username"]
							, "Type"_o= ""
							, "Default"_o= "admin"
							, "Description"_o= "Create this guest account at first boot and skip the interactive setup assistant.\n"
							"During an AppManager-hosted start, SSH agent setup uses this account if the bundle\n"
							"was created with --provision-enable-ssh enabled.\n"
							"The image bundle stores the settings for the first boot, whether an environment\n"
							"or a command-line window starts it.\n"
							"Use an empty username to skip provisioning and set up the guest manually\n"
							"with --environment-window. A normal start without provisioning requires an agent\n"
							"that was previously installed for this environment.\n"
							"Provisioning requires a macOS 27 or later host and guest restore image,\n"
							"and an AppManager built with the macOS 27 SDK or later."
						}
						, "ProvisionPassword?"_o=
						{
							"Names"_o= _o["--provision-password"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "The password for the provisioned user account.\n"
							"A random password is generated when left empty.\n"
							"Stored in Provisioning.json inside the image bundle."
						}
						, "ProvisionFullName?"_o=
						{
							"Names"_o= _o["--provision-full-name"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "The full name for the provisioned user account. Defaults to the username."
						}
						, "ProvisionAutoLogin?"_o=
						{
							"Names"_o= _o["--provision-auto-login"]
							, "Type"_o= true
							, "Default"_o= true
							, "Description"_o= "Log the provisioned user in automatically when the guest starts."
						}
						, "ProvisionEnableSSH?"_o=
						{
							"Names"_o= _o["--provision-enable-ssh"]
							, "Type"_o= true
							, "Default"_o= true
							, "Description"_o= "Save the setting that enables Remote Login for the provisioned user and permits AppManager to install the agent over SSH."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_CreateVMImage(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}

	void CAppManagerActor::fp_BuildCommandLine_Environments(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		auto EnvironmentManagement = o_CommandLine.f_AddSection("Environment Management", "Commands to manage AppManager launch environments (containers and virtual machines).");

		fp_BuildCommandLine_EnvironmentSettings(EnvironmentManagement);
		fp_BuildCommandLine_EnvironmentOperations(EnvironmentManagement);
#ifdef DPlatformFamily_macOS
		fp_BuildCommandLine_VirtualMachines(EnvironmentManagement);
#endif
		fp_BuildCommandLine_VMImages(EnvironmentManagement);
	}
}

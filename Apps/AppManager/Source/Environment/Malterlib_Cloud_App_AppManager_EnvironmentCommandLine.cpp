// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/CommandLine/TableRenderer>
#include <Mib/Encoding/JsonShortcuts>

#include "../Malterlib_Cloud_App_AppManager.h"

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
					, "Description"_o= "Name of the application whose storage confines the environment storage.\n"
					"The environment storage, with the agent files and state, lives inside that application's directory, so it\n"
					"can be placed on encrypted storage by using an application with encryption storage."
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
				"When empty, local environments run the AppManager executable itself."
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
						, "Type"_o=
						{
							"Names"_o= _o["--type"]
							, "Type"_o= COneOf{"Local"}
							, "Description"_o= "The environment type."
						}
						, SettingsOption_AgentApplication
						, fg_ParentApplicationOption()
						, SettingsOption_AutoStart
						, SettingsOption_OSDependencies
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
						, fStripDefault(SettingsOption_OSDependencies)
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
					, "Description"_o= "Removes an environment.\n"
					"The environment cannot be removed while applications reference it. Its storage is kept, and an environment added\n"
					"later with the same name and parent application uses it."
					, "Options"_o=
					{
						fg_NameOption()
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
	}

	void CAppManagerActor::fp_BuildCommandLine_Environments(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		auto EnvironmentManagement = o_CommandLine.f_AddSection("Environment Management", "Commands to manage AppManager launch environments.");

		fp_BuildCommandLine_EnvironmentSettings(EnvironmentManagement);
		fp_BuildCommandLine_EnvironmentOperations(EnvironmentManagement);
	}
}

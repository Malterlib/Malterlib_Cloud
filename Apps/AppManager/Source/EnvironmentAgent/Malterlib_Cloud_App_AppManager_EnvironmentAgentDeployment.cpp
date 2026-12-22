// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentDeployment.h"

namespace NMib::NCloud::NAppManager
{
	CAgentDeploymentSettings const &fg_GetAgentDeploymentSettings()
	{
		// Identify the agent from its executable-side settings. An AppManager launched later in the environment can inherit environment
		// variables.
		static CAgentDeploymentSettings s_Settings = []
			{
				CAgentDeploymentSettings Settings;

				try
				{
					CStr SettingsFile = CFile::fs_GetProgramDirectory() / "AppManagerSettings.json";
					if (CFile::fs_FileExists(SettingsFile))
					{
						CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(SettingsFile, true));

						Settings.m_bEnvironmentAgent = Json.f_GetMemberValue("EnvironmentAgent", false).f_Boolean();
						if (auto *pValue = Json.f_GetMember("EnvironmentHostID", EJsonType_String))
							Settings.m_EnvironmentHostID = pValue->f_String();
						if (auto *pValue = Json.f_GetMember("UserGroupNameTransform", EJsonType_String))
							Settings.m_UserGroupNameTransform = pValue->f_String();
						if (auto *pValue = Json.f_GetMember("EnvironmentStateRoot", EJsonType_String))
							Settings.m_EnvironmentStateRoot = pValue->f_String();
					}
				}
				catch (CException const &_Exception)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the deployment settings: {}", _Exception);
				}

				return Settings;
			}
			()
		;

		return s_Settings;
	}

	// Completes the settings of the distributed app of an environment agent from its deployment settings. Also creates the state root and the
	// directories that HOME and TMPDIR name.
	void fg_SetAgentAppSettings(CDistributedAppActor_Settings &o_Settings)
	{
		auto &Deployment = fg_GetAgentDeploymentSettings();

		for (auto pVariable : {"HOME", "TMPDIR"})
		{
			CStr Directory = fg_GetSys()->f_GetEnvironmentVariable(pVariable);
			if (Directory.f_IsEmpty())
				continue;

			try
			{
				if (!CFile::fs_FileExists(Directory))
					CFile::fs_CreateDirectory(Directory);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to create '{}' directory '{}': {}", pVariable, Directory, _Exception);
			}
		}

		if (!Deployment.m_EnvironmentStateRoot.f_IsEmpty())
		{
			try
			{
				if (!CFile::fs_FileExists(Deployment.m_EnvironmentStateRoot, EFileAttrib_Directory))
					CFile::fs_CreateDirectory(Deployment.m_EnvironmentStateRoot);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to create the state root '{}': {}", Deployment.m_EnvironmentStateRoot, _Exception);
			}

			o_Settings.m_RootDirectory = Deployment.m_EnvironmentStateRoot;
		}
	}
}

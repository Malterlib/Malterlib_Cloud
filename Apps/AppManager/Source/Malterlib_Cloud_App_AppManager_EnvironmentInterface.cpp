// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CAppManagerEnvironmentInterface::CAppManagerEnvironmentInterface()
	{
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_GetAgentInfo);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_LaunchApplication);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_StopApplication);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_TerminateApplication);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_RunScript);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_StageApplicationFiles);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_ApplyApplicationFiles);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_DiscardApplicationStage);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_RemoveApplicationStorage);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_ConfigureAgent);
		DPublishActorFunction(CAppManagerEnvironmentInterface::f_ShutdownEnvironment);
	}

	CAppManagerEnvironmentInterface::~CAppManagerEnvironmentInterface()
	{
	}

	CAppManagerEnvironmentHostInterface::CAppManagerEnvironmentHostInterface()
	{
		DPublishActorFunction(CAppManagerEnvironmentHostInterface::f_RegisterEnvironmentAgent);
		DPublishActorFunction(CAppManagerEnvironmentHostInterface::f_ReportApplicationState);
		DPublishActorFunction(CAppManagerEnvironmentHostInterface::f_RequestApplicationConnectionTicket);
		DPublishActorFunction(CAppManagerEnvironmentHostInterface::f_ReportEnvironmentUpdateState);
		DPublishActorFunction(CAppManagerEnvironmentHostInterface::f_RequestEnvironmentRestart);
	}

	CAppManagerEnvironmentHostInterface::~CAppManagerEnvironmentHostInterface()
	{
	}

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CAgentInfo::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Platform;
		_Stream % m_PlatformFamily;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CAgentInfo);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CEnvironmentLaunch::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Name;
		_Stream % m_Directory;
		_Stream % m_Executable;
		_Stream % m_Parameters;
		_Stream % m_RunAsUser;
		_Stream % m_RunAsGroup;
		_Stream % m_bRunAsUserHasShell;
		_Stream % m_RunAsUserPassword;
		_Stream % m_bDistributedApp;
		_Stream % m_InterfaceAddress;
		_Stream % m_LaunchID;
		_Stream % m_OSDependencies;
		_Stream % m_LowPortExecutables;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CEnvironmentLaunch);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CEnvironmentScript::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Description;
		_Stream % m_Script;
		_Stream % m_Application;
		_Stream % m_Directory;
		_Stream % m_Parameter;
		_Stream % m_Environment;
		_Stream % m_RunAsUser;
		_Stream % m_RunAsGroup;
		_Stream % m_RunAsUserPassword;
		_Stream % m_bRunAsUserHasShell;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CEnvironmentScript);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CStageFileContents::f_Stream(tf_CStream &_Stream)
	{
		_Stream % fg_Move(m_DataGenerator);
		_Stream % fg_Move(m_Subscription);
		_Stream % m_StartPosition;
	}

	// Stream the symlink target for every environment transfer. VersionManager negotiates that field separately in its own file protocol.
	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CStageFile::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_FilePath;
		_Stream % m_FileAttributes;
		_Stream % m_WriteTime;
		_Stream % m_FileSize;
		_Stream % m_SymlinkContents;
		_Stream % fg_Move(m_fGetDataGenerator);
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CStageFile);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CApplicationStage::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Name;
		_Stream % m_QueueSize;

		if constexpr (tf_CStream::mc_Direction == NStream::EStreamDirection_Consume)
			m_FilesGenerator = fg_Construct();

		_Stream % fg_Move(*m_FilesGenerator);
		_Stream % m_RunAsUser;
		_Stream % m_RunAsGroup;
		_Stream % m_bRunAsUserHasShell;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CApplicationStage);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CApplicationStageResult::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_StageID;
		_Stream % m_Directory;
		_Stream % m_StageDirectory;
		_Stream % fg_Move(m_fFinish);
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CApplicationStageResult);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CApplicationApply::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Name;
		_Stream % m_StageID;
		_Stream % m_Files;
		_Stream % m_OldFiles;
		_Stream % m_RunAsUser;
		_Stream % m_RunAsGroup;
		_Stream % m_bRunAsUserHasShell;
		_Stream % m_bFailOnExisting;
		_Stream % m_VersionExtraInfo;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CApplicationApply);

	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CApplicationStateChange::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_Application;
		_Stream % m_Status;
		_Stream % m_StatusSeverity;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CApplicationStateChange);

	// Released agents can be older than their host. Gate new stream fields by the negotiated version or raise the minimum supported
	// interface version for an incompatible change.
	template <typename tf_CStream>
	void CAppManagerEnvironmentInterface::CAgentConfig::f_Stream(tf_CStream &_Stream)
	{
		_Stream % m_AutoUpdateConfig;
		_Stream % m_OSDependencies;
		_Stream % m_AgentOSDependencies;
	}
	DMibDistributedStreamImplement(CAppManagerEnvironmentInterface::CAgentConfig);
}

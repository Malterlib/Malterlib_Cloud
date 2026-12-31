// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Concurrency/DistributedApp>
#include <Mib/Cloud/AppManager>

namespace NMib::NCloud
{
	NConcurrency::TCActor<NConcurrency::CDistributedAppActor> fg_ConstructApp_AppManager();

	auto fg_AppManager_UpdateRunAsUserPassword
		(
			NStr::CStr const &_RunAsUser
			, bool _bAccountExists
			, NStr::CStrSecure const &_SuppliedPassword
			, NStr::CStrSecure const &_ApplicationPassword
			, NContainer::TCMap<NStr::CStr, NStr::CStrSecure> &o_GeneratedPasswords
		)
		-> NStr::CStrSecure
	;

	auto fg_AppManager_RegisterInProcessFactory
		(
			NStr::CStr const &_ExecutablePath
			, NFunction::TCFunction<NConcurrency::TCActor<NConcurrency::CDistributedAppActor> ()> &&_fDistributedAppFactory
		)
		-> COnScopeExitShared
	;

	bool fg_AppManager_IsValidVMProvisionUsername(NStr::CStr const &_Username);
	fp64 fg_AppManager_ShutdownBudget(fp64 _MaxShutdownTime);

	struct CAppManagerContainerLaunch
	{
		NStr::CStr m_ContainerName;
		NStr::CStr m_Owner;                                         /// Labels the container so that only its owner removes it.
		NStr::CStr m_Hostname;                                      /// An empty name keeps the runtime default.
		NStr::CStr m_Image;
		NStr::CStr m_Network;
		uint64 m_MemoryLimitMB = 0;
		fp64 m_CPULimit = 0.0;
		bool m_bReadOnly = false;                                   /// A read-only root still has a writable /tmp tmpfs.
		NContainer::TCMap<NStr::CStr, NStr::CStr> m_Mounts;         /// Maps host paths or runtime volume names to container paths.
		NContainer::TCMap<NStr::CStr, NStr::CStr> m_ReadOnlyMounts; /// Maps host paths to read-only container paths.
		bool m_bAppleContainer = false;                             /// Selects the Apple runtime's read-only bind-mount syntax.
		NContainer::TCVector<NStr::CStr> m_ExtraArguments;
		NContainer::TCMap<NStr::CStr, NStr::CStr> m_AddHosts;       /// Maps host names to addresses, including runtime aliases such as host-gateway.
		NContainer::TCVector<NStr::CStr> m_PassEnvironment;         /// NAME forwards a client environment variable. NAME=value sets it explicitly.
		NStr::CStr m_WorkingDirectory;
		NStr::CStr m_Executable;                                    /// Path in the container's filesystem.
		NContainer::TCVector<NStr::CStr> m_Parameters;
	};

	NContainer::TCVector<NStr::CStr> fg_AppManager_BuildContainerRunArguments(CAppManagerContainerLaunch const &_Launch);
	bool fg_AppManager_ContainerErrorReportsMissing(NStr::CStr const &_RuntimeExecutable, NStr::CStr const &_ErrorOutput);
	bool fg_AppManager_ContainerVolumeErrorReportsMissing(NStr::CStr const &_RuntimeExecutable, NStr::CStr const &_ErrorOutput);
	NStr::CStr fg_AppManager_BuildAppleContainerApiServerPlist(NStr::CStr const &_ApiServer, NStr::CStr const &_AppRoot, NStr::CStr const &_InstallRoot);
	constexpr ch8 const *gc_pContainerOwnerLabel = "malterlib.appmanager.owner";
	NStr::CStr fg_AppManager_EnvironmentContainerName(NStr::CStr const &_TransformedEnvironmentName);
	NStr::CStr fg_AppManager_DataDeleteContainerName(NStr::CStr const &_TransformedEnvironmentName);

	/// Track a monotonic guest deferral window. Keep its original start time if activity resumes before the cooldown expires.
	struct CAppManagerGuestDeferral
	{
		void f_Update(bool _bActive, fp64 _Now);
		bool f_Defers(fp64 _Now) const;
		fp64 f_End() const;

		static fp64 fs_Now();

		static constexpr fp64 mc_LimitSeconds = 60.0 * 60.0;

		fp64 m_Start = 0.0;
		fp64 m_Finished = 0.0;
		bool m_bActive = false;
		bool m_bFinished = false;
	};

	NStr::CStr fg_AppManager_EnvironmentAgentAutoUpdateConfig(bool _bAgentPatchesOS, NEncoding::CEJsonSortedYaml const &_HostConfig);
	bool fg_AppManager_EnvironmentAgentAutomaticReboot(bool _bAgentPatchesOS, NEncoding::CEJsonSortedYaml const &_HostConfig);
	NStr::CStr fg_AppManager_SanitizeGuestText(NStr::CStr const &_Text, umint _MaxLength);
	NStr::CStr fg_AppManager_SanitizeGuestError(NStr::CStr const &_Error, umint _MaxLength);

	struct CAppManagerEnvironmentSocketDirectory
	{
		NStr::CStr m_SharedDirectory; /// Directory containing the per-environment directories. Empty for the temporary directory fallback.
		NStr::CStr m_EnvironmentDirectory;
		NStr::CStr m_SocketDirectory; /// A container can mount a dedicated subdirectory. Other users of the socket use the environment directory.
		NStr::CStr m_SocketPath;
	};

	auto fg_AppManager_EnvironmentSocketDirectory(NStr::CStr const &_RootDirectory, NStr::CStr const &_EnvironmentName, bool _bContainer, bool _bRunningAsRoot)
		-> CAppManagerEnvironmentSocketDirectory
	;
	void fg_AppManager_PrepareEnvironmentSocketDirectory(CAppManagerEnvironmentSocketDirectory const &_Directory);

	bool fg_AppManager_HostsFileHasHostName(NStr::CStr const &_Hosts, NStr::CStr const &_HostName);
	NStr::CStr fg_AppManager_EnvironmentHostName(NStr::CStr const &_ComputerName, NStr::CStr const &_EnvironmentName);
	bool fg_AppManager_ContainerSharesHostName(NContainer::TCVector<NStr::CStr> const &_ExtraArguments, NStr::CStr const &_Network);

	struct CAppManagerOSIdentity
	{
		NStr::CStr m_ID;                         /// Lowercase os-release ID on Linux, with "linux" as a fallback. Other IDs are "macos" and "windows".
		NContainer::TCVector<NStr::CStr> m_Like; /// Lowercase os-release ID_LIKE entries on Linux.
	};

	CAppManagerOSIdentity fg_AppManager_ParseOSRelease(NStr::CStr const &_Contents);
	CAppManagerOSIdentity fg_AppManager_GetOSIdentity();

	struct CAppManagerOSDependencyInstallScript
	{
		NContainer::TCVector<NStr::CStr> f_ShellArguments() const;

		NStr::CStr m_Script;                         /// The /bin/sh script of the package manager. Empty without packages for the operating system, or when they can't be installed.
		NContainer::TCVector<NStr::CStr> m_Packages; /// The arguments of the script.
	};

	auto fg_AppManager_GetOSDependencyInstallScript
		(
			CAppManagerOSIdentity const &_Identity
			, NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> const &_Dependencies
			, NStr::CStr &o_Error
		)
		-> CAppManagerOSDependencyInstallScript
	;

	bool fg_AppManager_HasLinkedParent(NStr::CStr const &_Directory, NStr::CStr const &_File);
	NStr::CStr fg_AppManager_FoldFileName(NStr::CStr const &_File);
	bool fg_AppManager_IsInPrivateDirectory(NStr::CStr const &_File);
#ifndef DPlatformFamily_Windows
	auto fg_AppManager_DeleteEnvironmentFiles
		(
			NStr::CStr const &_StorageDirectory
			, NContainer::TCSet<NStr::CStr> const &_KeptEntries
			, NFunction::TCFunctionNoAlloc<void ()> const &_fCheckAbort
		)
		-> bool
	;
#endif
	void fg_AppManager_DeleteApplicationFile(NStr::CStr const &_Directory, NStr::CStr const &_File);
	void fg_AppManager_CreateApplicationDirectory(NStr::CStr const &_Directory, NStr::CStr const &_RelativeDirectory);
	void fg_AppManager_SetApplicationDirectoryOwners
		(
			NStr::CStr const &_LinkDirectory
			, NStr::CStr const &_Directory
			, NContainer::TCSet<NStr::CStr> const &_RelativeDirectories
			, NStr::CStr const &_User
			, NStr::CStr const &_Group
			, NAtomic::TCAtomic<bool> const *_pAbort = nullptr
		)
	;
	NStr::CStr fg_AppManager_UntrustedDirectoryOwner(NStr::CStr const &_Directory);
	bool fg_AppManager_ApplicationFileNeedsOwners(NStr::CStr const &_Path, NStr::CStr const &_User, NStr::CStr const &_Group);
	NStr::CStr fg_AppManager_LowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable);
#ifdef DPlatformFamily_Linux
	NStr::CStr fg_AppManager_LowPortExecutableDigest(NStr::CStr const &_Path);
	NStr::CStr fg_AppManager_InstalledLowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable, NStr::CStr const &_InstalledDigest);
#endif
	auto fg_AppManager_ReplaceApplicationFiles
		(
			NStr::CStr const &_Directory
			, NStr::CStr const &_SourceDirectory
			, NContainer::TCVector<NStr::CStr> const &_OldFiles
			, NContainer::TCVector<NStr::CStr> const &_Files
			, NAtomic::TCAtomic<bool> const *_pAbort = nullptr
		)
		-> NContainer::TCVector<NStr::CStr>
	;
}

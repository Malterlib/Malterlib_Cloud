// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/CommandLine/TableRenderer>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::fp_BuildCommandLine(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		CDistributedAppActor::fp_BuildCommandLine(o_CommandLine);
		o_CommandLine.f_SetProgramDescription("Malterlib Cloud App Manager", "Manages malterlib cloud applications by providing services such as encryption at rest and automatic updates.");

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"LogLaunchesToStdErr?"_o=
					{
						"Names"_o= _o["--log-launches-to-stderr"]
						, "Default"_o= false
						, "Description"_o= "Log application launch output to stderr."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"AutoUpdateDelay?"_o=
					{
						"Names"_o= _o["--auto-update-delay"]
						, "Default"_o= fg_GetSys()
						->f_GetEnvironmentVariable("MalterlibAppManagerAutoUpdateDelay", CStr::fs_ToStr(fp64(mc_DefaultAutoUpdateDelay)))
						.f_ToFloat(fp64(mc_DefaultAutoUpdateDelay))
						, "Description"_o= "Delay wait when receiving new versions to wait for other version managers to also send their versions."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"UpdateNotificationTimeout?"_o=
					{
						"Names"_o= _o["--update-notification-timeout"]
						, "Default"_o= fp64(mc_DefaultUpdateNotificationTimeout)
						, "Description"_o= "Seconds an update waits for a subscriber that waits for its update notifications to handle one. At least 0.001."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"ShutdownTimeout?"_o=
					{
						"Names"_o= _o["--shutdown-timeout"]
						, "Default"_o= fp64(mp_Settings.m_KillHostsTimeoutOnShutdown)
						, "Description"_o= "Seconds the shutdown of the AppManager takes at most. Host connections end then, and environments and applications that still run "
						"a sixth of it before are force-stopped. At least 1."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"HostMonitorInterval?"_o=
					{
						"Names"_o= _o["--host-monitor-interval"]
						, "Type"_o= 0.0
						, "Description"_o= "Override host monitor interval."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"HostMonitorPatchInterval?"_o=
					{
						"Names"_o= _o["--host-monitor-patch-interval"]
						, "Type"_o= 0.0
						, "Description"_o= "Override host monitor patch interval."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"HostMonitorMemoryInterval?"_o=
					{
						"Names"_o= _o["--host-monitor-memory-interval"]
						, "Type"_o= 0.0
						, "Description"_o= "Override host monitor memory interval."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"EnableApplicationStatusSensors?"_o=
					{
						"Names"_o= _o["--application-status-sensors"]
						, "Default"_o= true
						, "Description"_o= "Enable application status sensors."
					}
				}
			)
		;

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"EnableEncryptionStatusSensors?"_o=
					{
						"Names"_o= _o["--encryption-status-sensors"]
						, "Default"_o= true
						, "Description"_o= "Enable application encryption sensors."
					}
				}
			)
		;

		auto ApplicationManagement = o_CommandLine.f_AddSection("Application Management", "Commands to manage AppManager applications.");

		auto SettingsOption_Executable = "Executable?"_o=
			{
				"Names"_o= _o["--executable"]
				, "Type"_o= ""
				, "Description"_o= "Start this executable when running application.\n"
				"Can contain sub-path.\n"
			}
		;
		auto SettingsOption_RunAsUser = "RunAsUser?"_o=
			{
				"Names"_o= _o["--run-as-user"]
				, "Type"_o= ""
				, "Description"_o= "Run the application as this user."
			}
		;
#ifdef DPlatformFamily_Windows
		auto SettingsOption_RunAsUserPassword = "RunAsUserPassword?"_o=
			{
				"Names"_o= _o["--run-as-user-password"]
				, "Type"_o= ""
				, "Description"_o= "Set the password for the run as user.\n"
				"This password is automatically set when a user is created. If you change it you can use this function to change the password used to launch the application."
			}
		;
		auto UpdateOption_RunAsUserPassword = "RunAsUserPassword?"_o=
			{
				"Names"_o= _o["--run-as-user-password"]
				, "Type"_o= ""
				, "Description"_o= "The password of the run as user that the settings of the new version switch the application to.\n"
				"When given, it is the password of the account: an update that creates a missing account gives it this password. Without it, an update "
				"creates a missing account with a password of its own, and takes the password of an existing account from another application that "
				"runs as the account."
			}
		;
#endif
		auto SettingsOption_RunAsGroup = "RunAsGroup?"_o=
			{
				"Names"_o= _o["--run-as-group"]
				, "Type"_o= ""
				, "Description"_o= "Run the application as this group."
			}
		;
		auto SettingsOption_RunAsUserHasShell = "RunAsUserHasShell?"_o=
			{
				"Names"_o= _o["--run-as-user-has-shell"]
				, "Type"_o= ""
				, "Description"_o= "The run as user gets created with shell access."
			}
		;
		auto SettingsOption_LaunchInProcess = "LaunchInProcess?"_o=
			{
				"Names"_o= _o["--launch-in-process"]
				, "Type"_o= true
				, "Description"_o= "Launch the application in the process of the AppManager.\n"
				"This is only useful when you have populated the in app registry. See fg_AppManager_RegisterInProcessFactory."
				" The default AppManager executable does not include any bundled applications inside the executable."
			}
		;
		auto SettingsOption_LaunchEnvironment = "LaunchEnvironment?"_o=
			{
				"Names"_o= _o["--launch-environment"]
				, "Type"_o= ""
				, "Description"_o= "Launch the application inside the named environment (a container or virtual machine managed by this AppManager).\n"
				"Set to an empty string to launch directly on the host (the default). See --environment-add."
			}
		;
		auto SettingsOption_DistributedApp = "DistributedApp?"_o=
			{
				"Names"_o= _o["--distributed-app"]
				, "Type"_o= true
				, "Description"_o= "Expect the app to register as a distributed app. This will cause the AppManager to wait for the app to register before."
				"returning from add, start and update operations."
			}
		;
		auto SettingsOption_UpdateGroup = "UpdateGroup?"_o=
			{
				"Names"_o= _o["--update-group"]
				, "Type"_o= ""
				, "Description"_o= "The group to use for coordinating updates with other AppManagers.\n"
			}
		;
		auto SettingsOption_Dependencies = "Dependencies?"_o=
			{
				"Names"_o= _o["--dependencies"]
				, "Type"_o= _o[""]
				, "Description"_o= "The applications this application is dependent on.\n"
			}
		;
		auto SettingsOption_StopOnDependencyFailure = "StopOnDependencyFailure?"_o=
			{
				"Names"_o= _o["--stop-on-dependency-failure"]
				, "Type"_o= true
				, "Description"_o= "If this application should automatically stop if one of it's dependencies unexpectedly exits. Defaults to true.\n"
			}
		;

		auto SettingsOption_BackupIncludeWildcards = "BackupIncludeWildcards?"_o=
			{
				"Names"_o= _o["--backup-include-wildcards"]
				, "Type"_o=
				{
					"*"_o= COneOfType{"", COneOf{nullptr}}
				}
				, "Description"_o= "The wildcard file searches to include in backups.\n"
				"Relative to application root. Only file name can have wildcards.\n"
				"Use ^ in the beginning of the file path to create a recursive search.\n"
				"Example: '{\"Logs/^*\": null, \"Files/^*\": \"Files2\"}'\n"
			}
		;

		auto SettingsOption_BackupExcludeWildcards = "BackupExcludeWildcards?"_o=
			{
				"Names"_o= _o["--backup-exclude-wildcards"]
				, "Type"_o= _o[""]
				, "Description"_o= "Whe wildcard for files to exclude from backup."
				"Relative to application root. Evaluated after include wild cards as a filtering step.\n"
			}
		;

		auto SettingsOption_BackupAddSyncFlagsWildcards = "BackupAddSyncFlagsWildcards?"_o=
			{
				"Names"_o= _o["--backup-add-sync-flags-wildcards"]
				, "Type"_o=
				{
					"*"_o= _o[""]
				}
				, "Description"_o= "Specify wildcards mapped to flags to add for files to back up.\n"
				"Relative to application root. Flags:\n"
				"@Indent=20\r"
				"   Append:          Append syncing. Any changes are assumed to be append only.\r"
				"   TransactionLog:  Should be used together with Append. This tells the backup manager to sync writes to disk as quickly as possible.\r"
				"\r"
				"Example: '{\"Logs/*\": [\"Append\"]}'\n"
			}
		;

		auto SettingsOption_BackupRemoveSyncFlagsWildcards = "BackupRemoveSyncFlagsWildcards?"_o=
			{
				"Names"_o= _o["--backup-remove-sync-flags-wildcards"]
				, "Type"_o=
				{
					"*"_o= _o[""]
				}
				, "Description"_o= "Specify wildcards mapped to flags to remove for files to back up.\n"
				"Relative to application root. Evaluated after add sync flags wildcards. Flags:\n"
				"@Indent=20\r"
				"   Append:          Append syncing. Any changes are assumed to be append only.\r"
				"   TransactionLog:  Should be used together with Append. This tells the backup manager to sync writes to disk as quickly as possible.\r"
				"\r"
				"Example: '{\"Logs/*.tmp\": [\"Append\"]}'\n"
			}
		;

		auto SettingsOption_BackupNewBackupIntervalHours = "BackupNewBackupIntervalHours?"_o=
			{
				"Names"_o= _o["--backup-new-backup-interval"]
				, "Type"_o= 0.0
				, "Description"_o= "Number of hours interval for creating new full backup snapshots. Set to 0 to disable. Defaults to 24 hours.\n"
			}
		;

		auto SettingsOption_BackupEnabled = "BackupEnabled?"_o=
			{
				"Names"_o= _o["--backup-enabled"]
				, "Type"_o= true
				, "Description"_o= "Enable backups for this application.\n"
			}
		;

		auto AddOption_AutoUpdate = "AutoUpdate?"_o=
			{
				"Names"_o= _o["--auto-update"]
				, "Default"_o= true
				, "Description"_o= "Automatically update the application."
			}
		;

		auto AddOption_UpdateTags = "UpdateTags?"_o=
			{
				"Names"_o= _o["--update-tags"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "When updating the application require these tags on the version to update to."
			}
		;
		auto AddOption_UpdateBranches = "UpdateBranches?"_o=
			{
				"Names"_o= _o["--update-branches"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "Update the application only for versions from these branches.\n"
				"Leave empty to allow any branch.\n"
				"Branches can be matched with wildcards.\n"
			}
		;
		auto AddOption_UpdateScriptPreUpdate = "UpdateScript_PreUpdate?"_o=
			{
				"Names"_o= _o["--update-script-pre-update"]
				, "Default"_o= ""
				, "Description"_o= "Set a script to run pre update.\n"
			}
		;
		auto AddOption_UpdateScriptPostUpdate = "UpdateScript_PostUpdate?"_o=
			{
				"Names"_o= _o["--update-script-post-update"]
				, "Default"_o= ""
				, "Description"_o= "Set a script to run post update.\n"
			}
		;
		auto AddOption_UpdateScriptPostLaunch = "UpdateScript_PostLaunch?"_o=
			{
				"Names"_o= _o["--update-script-post-launch"]
				, "Default"_o= ""
				, "Description"_o= "Set a script to run post launch.\n"
			}
		;
		auto AddOption_UpdateScriptOnError = "UpdateScript_OnError?"_o=
			{
				"Names"_o= _o["--update-script-on-error"]
				, "Default"_o= ""
				, "Description"_o= "Set a script to run when an error occurs during the update process.\n"
			}
		;

		fp_BuildCommandLine_Environments(o_CommandLine);

		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-add"]
					, "Description"_o=
						"Adds an application.\n"
						"By default the application will run as root."
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Default"_o= ""
							, "Description"_o= "Uniquely name the application.\n"
							"If left empty the name defaults to the package name when installing from a Versionanager, "
							"otherwise if --from-file or a null package is specified specifying a name is required."
						}
						, "FromFile?"_o=
						{
							"Names"_o= _o["--from-file"]
							, "Default"_o= false
							, "Description"_o= "Install the application from a local file or directory instead of downloading from version manager.\n"
							"The package must contain version info: VersionInfo.json, or a single file named *VersionInfo.json, in the root of a directory, "
							"or the first file named *VersionInfo.json in an archive. A directory that holds only one .tar, .tar.gz or .tar.zst "
							"file is read as that archive."
						}
						, "EncryptionStorage?"_o=
						{
							"Names"_o= _o["--encryption-storage"]
							, "Default"_o= ""
							, "Description"_o= "Select the file or device that should be the storage for encryption."
						}
						, "EncryptionFileSystem?"_o=
						{
							"Names"_o= _o["--encryption-file-system"]
							, "Type"_o= ""
							, "Description"_o= "Select the file system to use for encryption.\n"
							"Currently zfs, xfs and ext4 are supported."
						}
						, "ParentApplication?"_o=
						{
							"Names"_o= _o["--parent-application"]
							, "Default"_o= ""
							, "Description"_o= "Put this application as a child to another application, sharing the same root directory.\n"
							"The directory of this application will be: ParentApplicationDir/ApplicationName\n"
						}
						, "Version?"_o=
						{
							"Names"_o= _o["--version"]
							, "Type"_o= ""
							, "Description"_o= "The version to install from version manager.\n"
							"Defaults to the latest version available.\n"
						}
						, "VersionManagerPlatform?"_o=
						{
							"Names"_o= _o["--platform"]
							, "Type"_o= ""
							, "Description"_o= fg_Format("Version manager platform used when downloading version. Defaults to the same as this executable: {}", DMalterlibCloudPlatform)
						}
						, "ForceOverwrite?"_o=
						{
							"Names"_o= _o["--force-overwrite"]
							, "Default"_o= false
							, "Description"_o= "Force zfs to overwrite storage."
						}
						, "ForceInstall?"_o=
						{
							"Names"_o= _o["--force-install"]
							, "Default"_o= false
							, "Description"_o= "Force application install even if application directory already exists."
						}
						, "SettingsFromVersionInfo?"_o=
						{
							"Names"_o= _o["--settings-from-version-info"]
							, "Default"_o= true
							, "Description"_o= "Get settings from version info of the downloaded application."
						}
						, SettingsOption_Dependencies
						, SettingsOption_StopOnDependencyFailure
						, SettingsOption_Executable
						, "ExecutableParameters?"_o=
						{
							"Names"_o= _o["--executable-parameters"]
							, "Default"_o= _o["--daemon-run-standalone"]
							, "Type"_o= _o[""]
							, "Description"_o= "Run the application with these executable parameters."
						}
						, SettingsOption_RunAsUser
#ifdef DPlatformFamily_Windows
						, SettingsOption_RunAsUserPassword
#endif
						, SettingsOption_RunAsGroup
						, SettingsOption_RunAsUserHasShell
						, SettingsOption_LaunchInProcess
						, SettingsOption_LaunchEnvironment
						, SettingsOption_DistributedApp
						, SettingsOption_BackupEnabled
						, SettingsOption_BackupIncludeWildcards
						, SettingsOption_BackupExcludeWildcards
						, SettingsOption_BackupAddSyncFlagsWildcards
						, SettingsOption_BackupRemoveSyncFlagsWildcards
						, SettingsOption_BackupNewBackupIntervalHours
						, AddOption_AutoUpdate
						, AddOption_UpdateTags
						, AddOption_UpdateBranches
						, AddOption_UpdateScriptPreUpdate
						, AddOption_UpdateScriptPostUpdate
						, AddOption_UpdateScriptPostLaunch
						, AddOption_UpdateScriptOnError
						, "SelfUpdateSource?"_o=
						{
							"Names"_o= _o["--self-update-source"]
							, "Default"_o= false
							, "Description"_o= "Set this application as a source for self-updating the app manager.\n"
						}
						, SettingsOption_UpdateGroup
					}
					, "Parameters"_o=
					{
						"Package"_o=
						{
							"Type"_o= COneOfType{COneOf{nullptr}, ""}
							, "Description"_o= "The files needed to run the application.\n"
							"Can be a version manager application name, a directory, a .tar, .tar.gz or .tar.zst file or null. Will look for version manager applications"
							" by default. Specify --from-file to look for the package on disk. Specifying null will add a application with no package. "
							"Useful for example when you want to have an encrypted container shared between several applications."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AddApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-enable-self-update"]
					, "Description"_o= "Adds an AppManager application that is used for self updating this AppManager.\n"
					"This is a shortcut for doing --application-add with --self-update-source specified.\n"
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= "SelfUpdate"
						}
						, "FromFile?"_o=
						{
							"Names"_o= _o["--from-file"]
							, "Default"_o= false
							, "Description"_o= "Install the self update application from a local file or directory instead of downloading from version manager.\n"
							"When the package is an agent distribution for another platform (detected from its version info), it installs as "
							"the agent application SelfUpdate.<Platform> for that platform instead."
						}
						, "EncryptionStorage?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= ""
						}
						, "ParentApplication?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= ""
						}
						, "ForceOverwrite?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= false
						}
						, "ForceInstall?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= false
						}
						, "SettingsFromVersionInfo?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= true
						}
						, "ExecutableParameters?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= _o[]
						}
						, "SelfUpdateSource?"_o=
						{
							"Names"_o= _o[]
							, "Hidden"_o= true
							, "Description"_o= "Hidden"
							, "Default"_o= true
						}
						, AddOption_AutoUpdate
						, AddOption_UpdateTags
						, AddOption_UpdateBranches
						, AddOption_UpdateScriptPreUpdate
						, AddOption_UpdateScriptPostUpdate
						, AddOption_UpdateScriptPostLaunch
						, AddOption_UpdateScriptOnError
						, SettingsOption_UpdateGroup
						, "AgentPlatforms?"_o=
						{
							"Names"_o= _o["--agent-platforms"]
							, "Default"_o= _o[]
							, "Type"_o= _o[""]
							, "Description"_o= "Additionally install the AppManager distribution for these platforms as applications named SelfUpdate.<Platform>.\n"
							"These applications provide up to date agent executables for environments whose guests run another platform, "
							"for example Linux-arm64 for container environments on macOS hosts. They are kept current through the normal update pipeline.\n"
							"An entry can also be <Platform>=<Path> to install that platform's agent from a local file or directory instead, "
							"for example Linux-arm64=/opt/Deploy/AppManager_Linux_arm64.\n"
							"The platform of this host is skipped, since this host's self update source provides its agent.\n"
							"With --from-file the platform of the package is detected from its version info: a package for another platform "
							"installs as the agent application for that platform instead of as this host's self update source."
						}
					}
					, "Parameters"_o=
					{
						"Package?"_o=
						{
							"Default"_o= "AppManager"
							, "Description"_o= "Package AppManager defaulted for self update.\n"
							"With --from-file this is instead the local file or directory to install from."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnableSelfUpdate(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-change-settings"]
					, "Description"_o= "Change settings for application.\n"
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Unique name of the application to change settings for."
						}
						, SettingsOption_Dependencies
						, SettingsOption_StopOnDependencyFailure
						, SettingsOption_Executable
						, "ExecutableParameters?"_o=
						{
							"Names"_o= _o["--executable-parameters"]
							, "Type"_o= _o[""]
							, "Description"_o= "Run the application with these executable parameters."
						}
						, SettingsOption_RunAsUser
#ifdef DPlatformFamily_Windows
						, SettingsOption_RunAsUserPassword
#endif
						, SettingsOption_RunAsGroup
						, SettingsOption_RunAsUserHasShell
						, SettingsOption_LaunchInProcess
						, SettingsOption_LaunchEnvironment
						, SettingsOption_DistributedApp
						, SettingsOption_BackupEnabled
						, SettingsOption_BackupIncludeWildcards
						, SettingsOption_BackupExcludeWildcards
						, SettingsOption_BackupAddSyncFlagsWildcards
						, SettingsOption_BackupRemoveSyncFlagsWildcards
						, SettingsOption_BackupNewBackupIntervalHours
						, "AutoUpdate?"_o=
						{
							"Names"_o= _o["--auto-update"]
							, "Type"_o= true
							, "Description"_o= "Automatically update the application."
						}
						, "UpdateTags?"_o=
						{
							"Names"_o= _o["--update-tags"]
							, "Type"_o= _o[""]
							, "Description"_o= "When updating the application require these tags on the version to update to."
						}
						, "UpdateBranches?"_o=
						{
							"Names"_o= _o["--update-branches"]
							, "Type"_o= _o[""]
							, "Description"_o= "Update the application only for versions from these branches.\n"
							"Leave empty to allow any branch\n"
						}
						, "VersionManagerApplication?"_o=
						{
							"Names"_o= _o["--version-manager-application"]
							, "Type"_o= ""
							, "Description"_o= "Get updates from the version manager application with this name."
						}
						, "UpdateFromVersionInfo?"_o=
						{
							"Names"_o= _o["--update-from-version-info"]
							, "Default"_o= false
							, "Description"_o= "Update settings from the last installed version manager application info."
						}
						, "Force?"_o=
						{
							"Names"_o= _o["--force"]
							, "Default"_o= false
							, "Description"_o= "Force running the update process even if no settings are changed."
						}
						, "UpdateScript_PreUpdate?"_o=
						{
							"Names"_o= _o["--update-script-pre-update"]
							, "Type"_o= ""
							, "Description"_o= "Set a script to run pre update.\n"
						}
						, "UpdateScript_PostUpdate?"_o=
						{
							"Names"_o= _o["--update-script-post-update"]
							, "Type"_o= ""
							, "Description"_o= "Set a script to run post update.\n"
						}
						, "UpdateScript_PostLaunch?"_o=
						{
							"Names"_o= _o["--update-script-post-launch"]
							, "Type"_o= ""
							, "Description"_o= "Set a script to run post launch.\n"
						}
						, "UpdateScript_OnError?"_o=
						{
							"Names"_o= _o["--update-script-on-error"]
							, "Type"_o= ""
							, "Description"_o= "Set a script to run when an error occurs during the update process.\n"
						}
						, "SelfUpdateSource?"_o=
						{
							"Names"_o= _o["--self-update-source"]
							, "Type"_o= false
							, "Description"_o= "Set this application as a source for self-updating the app manager.\n"
						}
						, SettingsOption_UpdateGroup
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ChangeApplicationSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-list"]
					, "Description"_o= "List applications."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Display more extensive information about the applications."
						}
						, "ExtraVerbose?"_o=
						{
							"Names"_o= _o["--extra-verbose", "-vv"]
							, "Default"_o= false
							, "Description"_o= "Display even more extensive information about the applications."
						}
						, "Name?"_o=
						{
							"Names"_o= _o["--name"]
							, "Default"_o= ""
							, "Description"_o= "Unique name of the application to list. Leave empty to list all applications."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnumApplications(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-list-versions"]
					, "Description"_o= "List versions available to update to."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Display more extensive information about the versions."
						}
						, "Application?"_o=
						{
							"Names"_o= _o["--application"]
							, "Default"_o= ""
							, "Description"_o= "The application to list versions for.\n"
							"Leave empty to list all applications.\n"
						}
						, "ExtraPlatforms?"_o=
						{
							"Names"_o= _o["--platforms"]
							, "Type"_o= _o[""]
							, "Default"_o= _o[]
							, "Description"_o= "Add non-default platforms you want to include in the list.\n"
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ListAvailableVersions(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-remove"]
					, "Description"_o= "Remove the application."
					, "Parameters"_o=
					{
						"Name"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The name of the application to remove."
						}
					}
					, "Options"_o=
					{
						"Force?"_o=
						{
							"Names"_o= _o["--force"]
							, "Default"_o= false
							, "Description"_o= "Remove the application without waiting for an operation in progress.\n"
							"Pending launches are aborted and the stuck operation unwinds against the\n"
							"removed application. Use when the application is stuck launching or updating."
						}
						, "DeleteApplicationData?"_o=
						{
							"Names"_o= _o["--delete-application-data"]
							, "Default"_o= false
							, "Description"_o= "Delete the files of the application in the storage its launch environment manages.\n"
							"Without it the environment keeps them, and an application added later with the same name\n"
							"needs --force-install, which reuses them. Files in host storage are always kept."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RemoveApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-update-from-file"]
					, "Description"_o= "Update the application package from file.\n"
					"The package must contain version info: VersionInfo.json, or a single file named *VersionInfo.json, in the root of a directory, "
					"or the first file named *VersionInfo.json in an archive. A directory that holds only one .tar, .tar.gz or .tar.zst file is "
					"read as that archive."
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Unique name of the application to update."
						}
						, "UpdateSettings?"_o=
						{
							// The handler supplies the default so requests from clients that predate --update-settings can omit it.
							"Names"_o= _o["--update-settings"]
							, "Type"_o= true
							, "Description"_o= "Update settings with settings from the package. Defaults to true."
						}
#ifdef DPlatformFamily_Windows
						, UpdateOption_RunAsUserPassword
#endif
					}
					, "Parameters"_o=
					{
						"Package"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The files needed to run the application.\n"
							"Can be a directory, or a .tar, .tar.gz or .tar.zst file."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_UpdateApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-update"]
					, "Description"_o= "Update the application package from version manager."
					, "Options"_o=
					{
						"Name"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Description"_o= "Unique name of the application to update."
						}
						, "DryRun?"_o=
						{
							"Names"_o= _o["--dry-run"]
							, "Default"_o= false
							, "Description"_o= "Only list action to take, don't actually do the update."
						}
						, "UpdateSettings?"_o=
						{
							"Names"_o= _o["--update-settings"]
							, "Default"_o= false
							, "Description"_o= "Update settings with settings from downloaded app."
						}
#ifdef DPlatformFamily_Windows
						, UpdateOption_RunAsUserPassword
#endif
						, "RequiredTags?"_o=
						{
							"Names"_o= _o["--require-tags"]
							, "Type"_o= _o[""]
							, "Description"_o= "Require these tags for the version to update to."
						}
						, "VersionManagerPlatform?"_o=
						{
							"Names"_o= _o["--platform"]
							, "Type"_o= ""
							, "Description"_o= "Version manager platform used when downloading version. Defaults to the same as last installed version."
						}
					}
					, "Parameters"_o=
					{
						"Version?"_o=
						{
							"Default"_o= ""
							, "Description"_o= "The version to update to.\n"
							"Defaults to the latest version in the same branch.\n"
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_UpdateApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-stop"]
					, "Description"_o= "Stop the application, keeping any encryption loaded."
					, "Parameters"_o=
					{
						"Name"_o=
						{
							"Type"_o= ""
							, "Description"_o= "Unique name of the application to stop."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StopApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-restart"]
					, "Description"_o= "Restart the application, keeping any encryption loaded."
					, "Parameters"_o=
					{
						"Name"_o=
						{
							"Type"_o= ""
							, "Description"_o= "Unique name of the application to restart."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RestartApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--application-start"]
					, "Description"_o= "Start the application."
					, "Parameters"_o=
					{
						"Name"_o=
						{
							"Type"_o= ""
							, "Description"_o= "Unique name of the application to start."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StartApplication(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--remove-known-host"]
					, "Description"_o= "Remove a decommissioned host from the known hosts of update groups on this AppManager and the AppManagers connected to it.\n"
					"Refuses a host that is connected or still reports an application in the group. Fails, naming them, when AppManagers still list the host or "
					"can't be reached; run it again to retry them."
					, "Options"_o=
					{
						"Application"_o=
						{
							"Names"_o= _o["--application"]
							, "Default"_o= ""
							, "Description"_o= "The version manager application to remove the host from. Leave empty to remove it from all applications."
						}
						, "Group"_o=
						{
							"Names"_o= _o["--group"]
							, "Default"_o= ""
							, "Description"_o= "The update group to remove the host from. Leave empty to remove it from all groups."
						}
					}
					, "Parameters"_o=
					{
						"HostID"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The host ID to remove."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RemoveKnownHost(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ApplicationManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--cancel-all-updates"]
					, "Description"_o= "Cancel all running pending updates."
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_CancelAllUpdates(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		auto ExternalManagement = o_CommandLine.f_AddSection("External Dependencies", "Commands to manage external dependencies.");
		ExternalManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--version-manager-list"]
					, "Description"_o= "List connected version managers."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Display more extensive information."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_VersionManagerList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ExternalManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--cloud-manager-list"]
					, "Description"_o= "List connected cloud managers."
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Display more extensive information."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_CloudManagerList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ExternalManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--stored-update-notifications-list"]
					, "Description"_o= "List stored update notifications."
					, "Options"_o=
					{
						CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StoredUpdateNotificationList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
		ExternalManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--stored-update-notifications-clear"]
					, "Description"_o= "Clear stored update notifications."
					, "Options"_o=
					{
						CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StoredUpdateNotificationClear(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		fp_BuildCommandLine_HostMonitor(o_CommandLine);

		auto RebootManagement = o_CommandLine.f_AddSection("General", "General commands.");
		RebootManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--force-reboot"]
					, "Description"_o= "Reboot computer at once."
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					switch (co_await fp_Reboot(true))
					{
					case ERebootResult::mc_NotSupported: *_pCommandLine %= "Reboot not supported\n"; break;
					case ERebootResult::mc_Scheduled: *_pCommandLine %= "Reboot scheduled\n"; break;
					case ERebootResult::mc_AlreadyScheduled: *_pCommandLine %= "Reboot already scheduled\n"; break;
					}

					co_return 0;
				}
			)
		;
	}
}

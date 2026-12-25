// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/DistributedDaemon>
#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Process/Platform>
#include <Mib/Process/ProcessLaunchActor>

#include "Malterlib_Cloud_App_TestApp.h"

using namespace NMib;

namespace NMib::NCloud::NTest
{
	CTestAppActor::CTestAppActor()
		: CDistributedAppActor(CDistributedAppActor_Settings("TestApp"))
	{
	}

	void CTestAppActor::fp_BuildCommandLine(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		CDistributedAppActor::fp_BuildCommandLine(o_CommandLine);
		o_CommandLine.f_SetProgramDescription("Test App", "Test App.");

		o_CommandLine.f_RegisterGlobalOptions
			(
				{
					"UpdateType?"_o=
					{
						"Names"_o= _o["--update-type"]
						, "Type"_o= COneOf{"Independent", "OneAtATime", "AllAtOnce"}
						, "Description"_o= "Override the update type for the application."
					}
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--generate-sensor-readings"]
					, "Description"_o= "Generates a sensor reading."
					, "Options"_o=
					{
						"ReadingType?"_o=
						{
							"Names"_o= _o["--reading-type"]
							, "Type"_o= COneOf{"Float", "Version"}
							, "Default"_o= "Float"
							, "Description"_o= "Do error audit logs."
						}
						, "RandomValues?"_o=
						{
							"Names"_o= _o["--random-values"]
							, "Default"_o= true
							, "Description"_o= "Do error audit logs."
						}
					}
					, "Parameters"_o=
					{
						"NumReadings?"_o=
						{
							"Default"_o= 1
							, "Description"_o= "The number of readings to report."
						}
					}
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					bool bIsVersion = _Params["ReadingType"].f_String() == "Version";
					bool bRandomValues = _Params["RandomValues"].f_Boolean();

					CDistributedAppSensorReporter::CSensorInfo SensorInfo;
					if (bIsVersion)
					{
						SensorInfo.m_Identifier = "org.malterlib.testapp.test.version";
						SensorInfo.m_Name = "Test Sensor (version)";
						SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Version;
					}
					else
					{
						SensorInfo.m_Identifier = "org.malterlib.testapp.test";
						SensorInfo.m_Name = "Test Sensor";
						SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Float;
						SensorInfo.m_UnitDivisors = CDistributedAppSensorReporter::fs_BytesDivisors();
					}
					auto SensorReporter = co_await fp_OpenSensorReporter(fg_Move(SensorInfo));

					if (!SensorReporter.m_fReportReadings)
						co_return DMibErrorInstance("Invalid sensor reporter returned");

					umint nReadings = _Params["NumReadings"].f_Integer();

					TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
					for (umint iReading = 0; iReading < nReadings; ++iReading)
					{
						CDistributedAppSensorReporter::CSensorReading SensorReading;
						if (bIsVersion)
						{
							CDistributedAppSensorReporter::CVersion Version;
							Version.m_Identifier = "Ident";
							if (bRandomValues)
							{
								Version.m_Major = fg_Random().f_GetValue<uint32>(0, 999);
								Version.m_Minor = fg_Random().f_GetValue<uint32>(0, 999);
								Version.m_Revision = fg_Random().f_GetValue<uint32>(0, 999);
							}
							else
							{
								Version.m_Major = 13;
								Version.m_Minor = 3;
								Version.m_Revision = iReading;
							}
							SensorReading.m_Data = fg_Move(Version);
						}
						else
						{
							if (bRandomValues)
								SensorReading.m_Data = fg_GetRandomFloat().f_Pow(10) * 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0;
							else
								SensorReading.m_Data = fp64(iReading);
						}
						Readings.f_Insert(fg_Move(SensorReading));
					}

					co_await SensorReporter.m_fReportReadings(fg_Move(Readings));

					co_await fg_Move(SensorReporter.m_fReportReadings).f_Destroy();

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--set-sensor-status"]
					, "Description"_o= "Set sensor status."
					, "Parameters"_o=
					{
						"Status"_o=
						{
							"Type"_o= COneOf{"Ok", "Info", "Warning", "Error"}
							, "Default"_o= "Info"
							, "Description"_o= "The number of readings to report."
						}
					}
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					CDistributedAppSensorReporter::CSensorInfo SensorInfo;
					SensorInfo.m_Identifier = "org.malterlib.testapp.test.status";
					SensorInfo.m_Name = "Test Sensor (status)";
					SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Status;

					auto SensorReporter = co_await fp_OpenSensorReporter(fg_Move(SensorInfo));

					if (!SensorReporter.m_fReportReadings)
						co_return DMibErrorInstance("Invalid sensor reporter returned");

					CDistributedAppSensorReporter::CStatus Status;

					auto &StatusStr = _Params["Status"].f_String();

					Status.m_Description = "Test status '{}'"_f << StatusStr;

					if (StatusStr == "Ok")
						Status.m_Severity = NConcurrency::CDistributedAppSensorReporter::EStatusSeverity_Ok;
					else if (StatusStr == "Info")
						Status.m_Severity = NConcurrency::CDistributedAppSensorReporter::EStatusSeverity_Info;
					else if (StatusStr == "Warning")
						Status.m_Severity = NConcurrency::CDistributedAppSensorReporter::EStatusSeverity_Warning;
					else if (StatusStr == "Error")
						Status.m_Severity = NConcurrency::CDistributedAppSensorReporter::EStatusSeverity_Error;

					{
						TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
						auto &SensorReading = Readings.f_Insert();
						SensorReading.m_Data = fg_Move(Status);

						co_await SensorReporter.m_fReportReadings(fg_Move(Readings));
					}

					co_await fg_Move(SensorReporter.m_fReportReadings).f_Destroy();

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--generate-log-entries"]
					, "Description"_o= "Generates log entries."
					, "Parameters"_o=
					{
						"NumEntries?"_o=
						{
							"Default"_o= 1
							, "Description"_o= "The number of entries to report."
						}
					}
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					umint nEntries = _Params["NumEntries"].f_Integer();

					CDistributedAppLogReporter::CLogInfo LogInfo;

					LogInfo.m_Identifier = "org.malterlib.log.test";
					LogInfo.m_IdentifierScope = "Test";
					LogInfo.m_Name = "Malterlib Test";

					auto LogReporter = co_await fp_OpenLogReporter(LogInfo);

					TCVector<CDistributedAppLogReporter::CLogEntry> LogEntries;

					for (umint iEntry = 0; iEntry < nEntries; ++iEntry)
					{
						CDistributedAppLogReporter::CLogEntry LogEntry;
						LogEntry.m_Data.m_Message = "Test Log {}"_f << iEntry;
						LogEntries.f_Insert(fg_Move(LogEntry));
					}

					co_await LogReporter.m_fReportEntries(fg_Move(LogEntries));

					co_await fg_Move(LogReporter.m_fReportEntries).f_Destroy();

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--generate-audit-log-entries"]
					, "Description"_o= "Generates audit log entries."
					, "Parameters"_o=
					{
						"NumEntries?"_o=
						{
							"Default"_o= 1
							, "Description"_o= "The number of entries to report."
						}
					}
					, "Options"_o=
					{
						"Error?"_o=
						{
							"Names"_o= _o["--error"]
							, "Default"_o= false
							, "Description"_o= "Do error audit logs."
						}
					}
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					umint nEntries = _Params["NumEntries"].f_Integer();
					umint bError = _Params["Error"].f_Boolean();

					auto Auditor = mp_State.f_Auditor();

					for (umint iEntry = 0; iEntry < nEntries; ++iEntry)
					{
						if (bError)
							Auditor.f_Error("Test Log {}"_f << iEntry);
						else
							Auditor.f_Info("Test Log {}"_f << iEntry);
					}

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--get-log-report-depth"]
					, "Description"_o= "Gets the depth of the log reporting chain."
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					CDistributedAppLogReporter::CLogInfo LogInfo;

					LogInfo.m_Identifier = "org.malterlib.log.test";
					LogInfo.m_IdentifierScope = "Test";
					LogInfo.m_Name = "Malterlib Test";

					auto LogReporter = co_await fp_OpenLogReporter(LogInfo);

					TCVector<CDistributedAppLogReporter::CLogEntry> LogEntries;

					auto ReportResult = co_await LogReporter.m_fReportEntries(fg_Move(LogEntries));

					co_await fg_Move(LogReporter.m_fReportEntries).f_Destroy();

					co_await _pCommandLine->f_StdOut(CStrIO::CFormat("{}\n") << ReportResult.m_ReportDepth);

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--get-daemon-info"]
					, "Description"_o= "Gets the process ID and the max shutdown time of the running daemon."
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					CEJsonSorted Info;
					Info["ProcessID"] = int64(NProcess::NPlatform::fg_Process_GetCurrentUID());
					Info["MaxShutdownTime"] = mp_MaxShutdownTime;

					co_await _pCommandLine->f_StdOut(Info.f_ToString(nullptr) + "\n");

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--generate-huge-log-entries"]
					, "Description"_o= "Generates a log entries."
					, "Options"_o=
					{
						"NumEntries?"_o=
						{
							"Names"_o= _o["--num-entries"]
							, "Default"_o= 1
							, "Description"_o= "The number of entries to report."
						}
						, "EntrySize?"_o=
						{
							"Names"_o= _o["--entry-size"]
							, "Default"_o= 1024
							, "Description"_o= "The size of the entry in bytes."
						}
						, "LineSize?"_o=
						{
							"Names"_o= _o["--line-size"]
							, "Default"_o= 128
							, "Description"_o= "The size of the lines in bytes."
						}
					}
				}
				, [this](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					umint nEntries = _Params["NumEntries"].f_Integer();
					umint EntrySize = _Params["EntrySize"].f_Integer();
					umint LineSize = _Params["LineSize"].f_Integer();

					if (LineSize < 1 || LineSize > EntrySize)
						co_return DMibErrorInstance("Invalid line size");

					CDistributedAppLogReporter::CLogInfo LogInfo;

					LogInfo.m_Identifier = "org.malterlib.log.test";
					LogInfo.m_IdentifierScope = "Test";
					LogInfo.m_Name = "Malterlib Test";

					auto LogReporter = co_await fp_OpenLogReporter(LogInfo);

					TCVector<CDistributedAppLogReporter::CLogEntry> LogEntries;

					for (umint iEntry = 0; iEntry < nEntries; ++iEntry)
					{
						CDistributedAppLogReporter::CLogEntry LogEntry;
						for (umint iData = 0; iData < EntrySize;)
						{
							umint ThisTime = fg_Min(EntrySize - iData, LineSize);
							if (ThisTime >= 3)
								LogEntry.m_Data.m_Message += "<{sj*,sf }>\n"_f << "" << (ThisTime - 3);
							else
								LogEntry.m_Data.m_Message += "{sj*,sf#}\n"_f << "" << (ThisTime - 1);

							iData += ThisTime;
						}
						LogEntries.f_Insert(fg_Move(LogEntry));
					}

					co_await LogReporter.m_fReportEntries(fg_Move(LogEntries));

					co_await fg_Move(LogReporter.m_fReportEntries).f_Destroy();

					co_return 0;
				}
			)
		;

		o_CommandLine.f_GetDefaultSection().f_RegisterCommand
			(
				{
					"Names"_o= _o["--test-launch"]
					, "Description"_o= "Launch application from context of TestApp."
					, "Options"_o=
					{
						"LaunchUser?"_o=
						{
							"Names"_o= _o["--user"]
							, "Default"_o= ""
							, "Description"_o= "The user to launch as."
						}
						, "LaunchGroup?"_o=
						{
							"Names"_o= _o["--group"]
							, "Default"_o= ""
							, "Description"_o= "The group to launch as."
						}
						, "LaunchInUserSession?"_o=
						{
							"Names"_o= _o["--launch-in-user-session"]
							, "Default"_o= false
							, "Description"_o= "Launch the application in user session."
						}
					}
					, "Parameters"_o=
					{
						"Executable"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The executable to launch."
						}
						, "CommandLineParams...?"_o=
						{
							"Type"_o= _o[""]
							, "Default"_o= _o[]
							, "Description"_o= "Parameters to send to launch."
						}
					}
				}
				, [](CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<uint32>
				{
					TCActor<CProcessLaunchActor> LaunchActor = fg_Construct();
					auto AsyncDestroy = co_await fg_AsyncDestroy(LaunchActor);

					auto Excutable = _Params["Executable"].f_String();

					CProcessLaunchActor::CSimpleLaunch SimpleLaunch(Excutable, {}, {}, CProcessLaunchActor::ESimpleLaunchFlag::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode);
					SimpleLaunch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
					SimpleLaunch.m_Params.m_Parameters = CProcessLaunchParams::fs_GetParams(_Params["CommandLineParams"].f_StringArray());
					SimpleLaunch.m_Params.m_bAllowExecutableLocate = true;
					SimpleLaunch.m_Params.m_bLaunchInUserSession = _Params["LaunchInUserSession"].f_Boolean();
					SimpleLaunch.m_Params.m_RunAsUser = _Params["LaunchUser"].f_String();
					SimpleLaunch.m_Params.m_RunAsGroup = _Params["LaunchGroup"].f_String();

					auto Results = co_await LaunchActor.f_Bind<&CProcessLaunchActor::f_LaunchSimple>(fg_Move(SimpleLaunch));
					for (auto &Output : Results.m_Output)
					{
						if (Output.m_Type == EProcessLaunchOutputType_StdOut)
							co_await _pCommandLine->f_StdOut(Output.m_Output);
						else
							co_await _pCommandLine->f_StdErr(Output.m_Output);
					}

					co_return 0;
				}
			)
		;
	}

	void CTestAppActor::fp_PopulateAppInterfaceInfo
		(
			CDistributedAppInterfaceServer::CRegisterInfo &o_RegisterInfo
			, CDistributedAppInterfaceServer::CConfigFiles &o_ConfigFiles
			, NEncoding::CEJsonSorted const &_Params
		)
	{
		CDistributedAppActor::fp_PopulateAppInterfaceInfo(o_RegisterInfo, o_ConfigFiles, _Params);

		if (auto pValue = _Params.f_GetMember("UpdateType", EJsonType_String))
		{
			CStr UpdateType = pValue->f_String();
			if (UpdateType == "Independent")
				o_RegisterInfo.m_UpdateType = EDistributedAppUpdateType_Independent;
			else if (UpdateType == "OneAtATime")
				o_RegisterInfo.m_UpdateType = EDistributedAppUpdateType_OneAtATime;
			else if (UpdateType == "AllAtOnce")
				o_RegisterInfo.m_UpdateType = EDistributedAppUpdateType_AllAtOnce;
		}
	}

	TCFuture<void> CTestAppActor::fp_StartApp(NEncoding::CEJsonSorted const _Params)
	{
		if (auto pValue = _Params.f_GetMember("Daemon_MaxShutdownTime"))
			mp_MaxShutdownTime = pValue->f_Float();

		co_return {};
	}

	TCFuture<void> CTestAppActor::fp_StopApp()
	{
		co_return {};
	}
}

namespace NMib::NCloud
{
	TCActor<CDistributedAppActor> fg_ConstructApp_TestApp()
	{
		return fg_Construct<NTest::CTestAppActor>();
	}
}

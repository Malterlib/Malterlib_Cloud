// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Platform>

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Encoding/Base64>
#include <Mib/Concurrency/LogError>
#include <Mib/File/File>
#include "Malterlib_Cloud_App_CodeSigningManager.h"

namespace NMib::NCloud::NCodeSigningManager
{
	auto CCodeSigningManagerActor::CSigningCert::f_GetKey() const -> CSigningCertKey const &
	{
		return TCMap<CSigningCertKey, CSigningCert>::fs_GetKey(*this);
	}

	CStr const &CCodeSigningManagerActor::CSignSession::f_GetSignID() const
	{
		return TCMap<CStr, CSignSession>::fs_GetKey(*this);
	}

	CCodeSigningManagerActor::CCodeSigningManagerActor()
		: CDistributedAppActor(CDistributedAppActor_Settings("CodeSigningManager").f_AuditCategory("Malterlib/Cloud/CodeSigningManager"))
	{
	}

	CCodeSigningManagerActor::~CCodeSigningManagerActor() = default;

	TCFuture<void> CCodeSigningManagerActor::fp_StartApp(CEJsonSorted const _Params)
	{
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> NException::CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("The code signing manager stopped during startup");
					return {};
				}
			)
		;

		{
			auto CaptureExceptions = co_await (g_CaptureExceptions % "Cannot read the timestamp settings");

			if (auto *pServers = mp_State.m_ConfigDatabase.m_Data.f_GetMember("TimestampServers", EJsonType_Array))
				mp_TimestampOptions.m_TimestampURLs = pServers->f_StringArray();
			else
				mp_TimestampOptions.m_TimestampURLs = {gc_Str<"http://timestamp.digicert.com">.m_Str, gc_Str<"http://timestamp.sectigo.com">.m_Str};

			if (auto *pCerts = mp_State.m_ConfigDatabase.m_Data.f_GetMember("TimestampTrustedCACertificates", EJsonType_Array))
			{
				mp_TimestampOptions.m_TimestampTrustedCACertificates.f_Clear();
				for (auto const &Cert : pCerts->f_Array())
				{
					if (Cert.f_IsBinary())
						mp_TimestampOptions.m_TimestampTrustedCACertificates.f_InsertLast(Cert.f_Binary());
					else if (Cert.f_IsString())
					{
						auto CaptureExceptions = co_await (g_CaptureExceptions % "Cannot decode a Base64 certificate in TimestampTrustedCACertificates");
						CByteVector Decoded;
						fg_Base64Decode(Cert.f_String(), Decoded);
						mp_TimestampOptions.m_TimestampTrustedCACertificates.f_InsertLast(Decoded);
					}
				}
			}
		}

		mp_SecretsManagerSubscription = co_await mp_State.m_TrustManager->f_SubscribeTrustedActors<CSecretsManager>(CSecretsManager::EProtocolVersion_SupportMapSecrets);

		{
			auto Result = co_await mp_SecretsManagerSubscription.f_OnActor
				(
					g_ActorFunctor / [this](TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
					{
						co_await fp_SecretsManagerAddedWithRetry(_SecretsManager, _ActorInfo);

						co_return {};
					}
					, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _SecretsManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
					{
						fp_SecretsManagerRemoved(_SecretsManager, _ActorInfo) > fg_LogError("Mib/Cloud/CodeSigningManager", "Cannot handle a secrets manager disconnect");

						co_return {};
					}
				)
				.f_Wrap()
			;

			if (!Result)
				DMibLog(Error, "Cannot subscribe to secrets manager changes: {}", Result.f_GetExceptionStr());
		}

		mp_SensorUpdateTimerSubscription = co_await fg_RegisterTimer
			(
				24.0 * 60.0 * 60.0
				, [this]() -> TCFuture<void>
				{
					co_await (fp_Authority_UpdateSensors() + fp_SigningCert_UpdateSensors());

					co_return {};
				}
			)
		;

		co_await fp_SigningCert_UpdateSensors();
		co_await fp_Authority_UpdateSensors();
		co_await fp_SetupPermissions();

		{
			// Remove abandoned jobs before publishing the interface so cleanup cannot delete a new upload.
			auto BlockingActor = fg_BlockingActor();
			auto CleanupResult = co_await
				(
					g_Dispatch(BlockingActor) / [Path = mp_State.m_RootDirectory / "CodeSigningJobs"]
					{
						if (CFile::fs_FileExists(Path))
							CFile::fs_DeleteDirectoryRecursive(Path);
					}
				)
				.f_Wrap()
			;

			if (!CleanupResult)
				DMibLog(Error, "Cannot remove leftover signing jobs: {}", CleanupResult.f_GetExceptionStr());
		}

		co_await fp_Publish();

		co_return {};
	}

	TCFuture<void> CCodeSigningManagerActor::fp_SetupPermissions()
	{
		TCSet<CStr> Permissions;

		Permissions["CodeSigningManager/CommandAll"];
		Permissions["CodeSigningManager/Command/SignFiles"];
		Permissions["CodeSigningManager/SignAll"];
		Permissions["CodeSigningManager/Sign/*"];

		co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RegisterPermissions, Permissions);

		TCVector<CStr> SubscribePermissions;
		SubscribePermissions.f_Insert("CodeSigningManager/*");

		mp_Permissions = co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_SubscribeToPermissions, SubscribePermissions, fg_ThisActor(this));

		co_return {};
	}

	TCFuture<void> CCodeSigningManagerActor::fp_Destroy()
	{
		co_await fg_Move(mp_InitSensorReporterSequencer).f_Destroy().f_Wrap() > fg_LogError("Mib/Cloud/CodeSigningManager", "Cannot shut down the sensor registration sequencer");

		{
			TCFutureVector<void> DestroyTasks;

			for (auto &Entry : mp_SignSessions)
			{
				if (Entry.m_FileTransferReceive)
					fg_Move(Entry.m_FileTransferReceive).f_Destroy() > DestroyTasks;

				auto Path = Entry.m_WorkDirectory;
				if (!Path.f_IsEmpty())
				{
					auto BlockingActor = NConcurrency::fg_BlockingActor();
					NConcurrency::g_Dispatch(BlockingActor) / [Path]() -> NConcurrency::TCFuture<void>
						{
							auto Capture = co_await (NConcurrency::g_CaptureExceptions % "Cannot remove the signing job directory");
							if (NFile::CFile::fs_FileExists(Path))
								NFile::CFile::fs_DeleteDirectoryRecursive(Path);
							co_return {};
						}
						> DestroyTasks
					;
				}
			}

			co_await fg_AllDoneWrapped(DestroyTasks);
			mp_SignSessions.f_Clear();
		}

		co_await mp_CodeSigningInterface.f_Destroy().f_Wrap() > fg_LogError("Mib/Cloud/CodeSigningManager", "Cannot shut down the signing interface");

		co_await CDistributedAppActor::fp_Destroy();

		co_return {};
	}

	TCFuture<void> CCodeSigningManagerActor::fp_StopApp()
	{
		mp_Permissions.f_Clear();

		TCFutureVector<void> Destroys;
		mp_SecretsManagerSubscription.f_Destroy() > Destroys;

		co_await fg_AllDoneWrapped(Destroys);

		co_return {};
	}
}

namespace NMib::NCloud
{
	TCActor<CDistributedAppActor> fg_ConstructApp_CodeSigningManager()
	{
		return fg_Construct<NCodeSigningManager::CCodeSigningManagerActor>();
	}
}

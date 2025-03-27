// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/DistributedDaemon>
#include <Mib/Concurrency/DistributedActorTrustManager>
#include <Mib/Concurrency/ActorSequencerActor>
#include <Mib/Concurrency/Actor/Timer>
#include <Mib/Cloud/CodeSigningManager>
#include <Mib/Cloud/SecretsManager>
#include <Mib/Cryptography/Certificate>
#include <Mib/Cryptography/SignFiles>

namespace NMib::NCloud::NCodeSigningManager
{
	struct CCodeSigningManagerActor : public CDistributedAppActor
	{
		CCodeSigningManagerActor();
		~CCodeSigningManagerActor();

	private:
		using EStatusSeverity = CDistributedAppSensorReporter::EStatusSeverity;

		struct CStatus
		{
			CStr m_Description;
			EStatusSeverity m_Severity = CDistributedAppSensorReporter::EStatusSeverity_Ok;
		};

		struct CCertificateAndKey
		{
			CByteVector m_Certificate;
			CSecureByteVector m_Key;
			CByteVector m_PostQuantumCertificate;
			CSecureByteVector m_PostQuantumKey;
		};

		struct CAuthority
		{
			CStr const &f_GetName() const;
			CSecretsManager::CSecretID f_GetPrivateSecretID() const;
			static bool fs_IsValidName(CStr const &_Name);

			CByteVector m_Certificate;
			CByteVector m_PostQuantumCertificate;
			CPublicKeySetting m_PublicKeySetting = CPublicKeySettings_EC_Secp521r1{};
			CTime m_Created;
			CTime m_LastModified;

			CStatus m_Status;
			TCMap<TCWeakDistributedActor<CSecretsManager>, CTime> m_SecretsManagers;
			CDistributedAppSensorReporter::CSensorReporter m_SensorReporter_Status;
			CDistributedAppSensorReporter::CSensorReporter m_SensorReporter_Expire;
			bool m_bSensorsRegistered = false;
		};

		struct CSigningCertKey
		{
			template <typename tf_CStr>
			void f_Format(tf_CStr &o_Str) const;

			auto operator <=> (CSigningCertKey const &_Right) const = default;

			CSecretsManager::CSecretID f_GetSecretID() const;
			CStr f_GetSecretIDName() const;

			CStr m_Authority;
			CStr m_Name;
		};

		struct CSigningCert
		{
			CSigningCertKey const &f_GetKey() const;
			CSecretsManager::CSecretID f_GetPrivateSecretID() const;
			static bool fs_IsValidName(CStr const &_Name);

			CByteVector m_Certificate;
			CByteVector m_PostQuantumCertificate;
			CPublicKeySetting m_PublicKeySetting = CPublicKeySettings_EC_Secp521r1{};
			CTime m_Created;
			CTime m_LastModified;

			CStatus m_Status;
			TCMap<TCWeakDistributedActor<CSecretsManager>, CTime> m_SecretsManagers;
			CDistributedAppSensorReporter::CSensorReporter m_SensorReporter_Status;
			CDistributedAppSensorReporter::CSensorReporter m_SensorReporter_Expire;
			bool m_bSensorsRegistered = false;
		};

		struct CCodeSigningInterface : public NCloud::CCodeSigningManager
		{
			TCFuture<CSignFiles::CResult> f_SignFiles(CSignFiles _Params) override;

			DMibDelegatedActorImplementation(CCodeSigningManagerActor);
		};

		struct CSignSession
		{
			CStr const &f_GetSignID() const;

			TCActor<NCloud::CFileTransferReceive> m_FileTransferReceive;
			CStr m_WorkDirectory;
			CStr m_InputDirectory;
		};

		void fp_BuildCommandLine(CDistributedAppCommandLineSpecification &o_CommandLine) override;

		TCFuture<void> fp_Destroy() override;

		TCFuture<void> fp_StartApp(NEncoding::CEJsonSorted const _Params) override;
		TCFuture<void> fp_StopApp() override;
		TCFuture<void> fp_Publish();
		TCFuture<void> fp_SetupPermissions();
		TCFuture<void> fp_RegisterSensors();

		TCFuture<uint32> fp_CommandLine_AuthorityCreate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_AuthorityList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_AuthorityResync(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_AuthorityInfo(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		TCFuture<uint32> fp_CommandLine_SigningCertCreate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_SigningCertList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_SigningCertResync(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_SigningCertReissue(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		TCFuture<void> fp_SecretsManagerAddedWithRetry(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info);

		TCFuture<void> fp_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info);
		TCFuture<void> fp_SecretsManagerRemoved(TCWeakDistributedActor<CActor> _SecretsManager, CTrustedActorInfo _ActorInfo);

		auto fp_GenerateSigningCertCertificate(CStr _AuthorityName, CCertificateAndKey _AuthorityCertificates, CPublicKeySetting _PublicKeySetting, CStr _SigningCertName)
			-> TCFuture<CCertificateAndKey>
		;

		TCFuture<void> fp_Authority_UpdateSensor(CStr _Authority);
		TCFuture<void> fp_Authority_UpdateSensors();
		TCFuture<void> fp_Authority_RegisterSensors(CStr _Authority);
		TCFuture<void> fp_Authority_UpdateStatusSensor(CStr _Authority, EStatusSeverity _Severity, CStr _Status);
		void fp_Authority_UpdateStatus(CAuthority &o_Authority, EStatusSeverity _Severity, CStr const &_Status);
		TCFuture<void> fp_Authority_Add(TCDistributedActor<CSecretsManager> _SecretsManager, CSecretsManager::CSecretID _SecretID);
		void fp_Authority_UseRemaining(CAuthority &o_Authority);
		TCFuture<void> fp_Authority_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info);
		void fp_Authority_StoreSecrets
			(
				TCVector<TCTrustedActor<CSecretsManager>> const &_SecretManagers
				, CStr const &_Name
				, CPublicKeySetting const &_PublicKeySetting
				, CTime const &_Created
				, CTime const &_Modified
				, CCertificateAndKey const &_Certificate
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
			)
		;
		static void fsp_StoreSecretPair
			(
				TCTrustedActor<CSecretsManager> const &_SecretsManager
				, CSecretsManager::CSecretID const &_PrivateSecretID
				, CSecretsManager::CSecretProperties const &_PrivateProperties
				, CSecretsManager::CSecretID const &_PublicSecretID
				, CSecretsManager::CSecretProperties const &_PublicProperties
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
			)
		;
		static bool fsp_IsKeyOfCertificate(CSecureByteVector const &_PrivateKey, CByteVector const &_Certificate);
		static bool fsp_AreKeysOfCertificates(CCertificateAndKey const &_Certificates);
		TCFuture<CCertificateAndKey> fp_Authority_FetchPrivateKeys(CStr _AuthorityName, CCertificateAndKey _Certificates);

		TCFuture<CCertificateAndKey> fp_SigningCert_FetchCertificateAndKey(CSigningCertKey _SigningCertKey);
		TCFuture<void> fp_SigningCert_UpdateSensor(CSigningCertKey _SigningCertKey);
		TCFuture<void> fp_SigningCert_UpdateSensors();
		TCFuture<void> fp_SigningCert_RegisterSensors(CSigningCertKey _SigningCertKey);
		TCFuture<void> fp_SigningCert_UpdateStatusSensor(CSigningCertKey _SigningCertKey, EStatusSeverity _Severity, CStr _Status);
		void fp_SigningCert_UpdateStatus(CSigningCert &o_SigningCert, EStatusSeverity _Severity, CStr const &_Status);
		TCFuture<void> fp_SigningCert_Add(TCDistributedActor<CSecretsManager> _SecretsManager, CSecretsManager::CSecretID _SecretID);
		void fp_SigningCert_UseRemaining(CSigningCert &o_SigningCert);
		TCFuture<void> fp_SigningCert_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info);
		void fp_SigningCert_StoreSecrets
			(
				TCVector<TCTrustedActor<CSecretsManager>> const &_SecretManagers
				, CAuthority const &_Authority
				, CSigningCertKey const &_Key
				, CPublicKeySetting const &_PublicKeySetting
				, CTime const &_Created
				, CTime const &_Modified
				, CCertificateAndKey const &_Certificate
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
				, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
			)
		;

		static constexpr umint mcp_MaxCommonNameLength = 64;
		static constexpr int64 mcp_MinRSASize = 3072;
		static constexpr ch8 const *mcp_pAuthoritySemanticPrefix = "org.malterlib.codesign.authority#";
		static constexpr ch8 const *mcp_pAuthorityPublicFolder = "org.malterlib.codesign.authority.public";
		static constexpr ch8 const *mcp_pAuthorityPrivateFolder = "org.malterlib.codesign.authority.private";

		static constexpr ch8 const *mcp_pSigningCertSemanticPrefix = "org.malterlib.codesign.signingcert#";
		static constexpr ch8 const *mcp_pSigningCertPublicFolder = "org.malterlib.codesign.signingcert.public";
		static constexpr ch8 const *mcp_pSigningCertPrivateFolder = "org.malterlib.codesign.signingcert.private";

		TCMap<CStr, CAuthority> mp_Authorities;
		TCMap<CSigningCertKey, CSigningCert> mp_SigningCerts;
		TCMap<CStr, CSignSession> mp_SignSessions;

		TCDistributedActorInstance<CCodeSigningInterface> mp_CodeSigningInterface;

		CTrustedPermissionSubscription mp_Permissions;

		TCTrustedActorSubscription<CSecretsManager> mp_SecretsManagerSubscription;
		TCMap<TCWeakDistributedActor<CSecretsManager>, CStr> mp_LastSecretsManagerError;
		TCSet<TCWeakDistributedActor<CSecretsManager>> mp_RetryingSecretsManagers;
		TCMap<TCWeakDistributedActor<CSecretsManager>, CActorSubscription> mp_SigningCertSubscriptions;
		TCMap<TCWeakDistributedActor<CSecretsManager>, CActorSubscription> mp_AuthoritySubscriptions;

		CSequencer mp_InitSensorReporterSequencer{"CodeSigningManagerActor InitSensorReporterSequencer"};
		CActorSubscription mp_SensorUpdateTimerSubscription;

		NCryptography::CTimestampOptions mp_TimestampOptions;
	};
}

#include "Malterlib_Cloud_App_CodeSigningManager.hpp"

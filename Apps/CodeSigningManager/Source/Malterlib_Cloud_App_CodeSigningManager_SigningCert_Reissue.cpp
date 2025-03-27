// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>

namespace NMib::NCloud::NCodeSigningManager
{
	TCFuture<uint32> CCodeSigningManagerActor::fp_CommandLine_SigningCertReissue(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Auditor = f_Auditor();

		CStr SigningCertName = _Params["SigningCert"].f_String();
		CStr AuthorityName = _Params["Authority"].f_String();
		int64 Days = _Params["Days"].f_Integer();

		CTime MinExpireTime = CTime::fs_NowUTC() + CTimeSpanConvert::fs_CreateDaySpan(Days);

		auto AllSecretManagers = fg_VectorFromContainer(mp_SecretsManagerSubscription.m_Actors);

		bool bFailed = false;
		TCVector<CSigningCertKey> SigningCerts;
		for (auto &SigningCert : mp_SigningCerts)
		{
			auto &SigningCertKey = SigningCert.f_GetKey();
			if (!SigningCertName.f_IsEmpty() && SigningCertKey.m_Name != SigningCertName)
				continue;

			if (!AuthorityName.f_IsEmpty() && SigningCertKey.m_Authority != AuthorityName)
				continue;

			auto *pAuthority = mp_Authorities.f_FindEqual(SigningCertKey.m_Authority);

			if (!pAuthority)
			{
				*_pCommandLine %= "Unknown authority '{}' for signing certificate '{}'\n"_f << SigningCertKey.m_Authority << SigningCertKey.m_Name;
				bFailed = true;
				continue;
			}

			SigningCerts.f_Insert(SigningCertKey);
		}

		if (SigningCerts.f_IsEmpty() && !bFailed && !(SigningCertName.f_IsEmpty() && AuthorityName.f_IsEmpty()))
		{
			*_pCommandLine %= "No signing certificate matches the selection.\n";
			bFailed = true;
		}

		for (auto &SigningCertKey : SigningCerts)
		{
			CSigningCert *pSigningCert = nullptr;
			CAuthority *pAuthority = nullptr;

			auto OnResume = co_await fg_OnResume
				(
					[&]() -> NException::CExceptionPointer
					{
						if (mp_State.m_bStoppingApp || f_IsDestroyed())
							return DMibErrorInstance("The code signing manager is stopping");

						pSigningCert = mp_SigningCerts.f_FindEqual(SigningCertKey);
						if (!pSigningCert)
							return DMibErrorInstance("Signing certificate '{}' is no longer available"_f << SigningCertKey);

						pAuthority = mp_Authorities.f_FindEqual(SigningCertKey.m_Authority);
						if (!pAuthority)
							return DMibErrorInstance("Authority '{}' is no longer available"_f << SigningCertKey.m_Authority);

						return {};
					}
				)
			;

			NTime::CTime ExpireTime;
			try
			{
				ExpireTime = CCertificate::fs_GetCertificateExpirationTime(pSigningCert->m_Certificate);
			}
			catch (CException const &_Exception)
			{
				*_pCommandLine %= "Cannot read the classical certificate expiration time for '{}': {}\n"_f << SigningCertKey << _Exception;
				bFailed = true;
				continue;
			}

			if (ExpireTime >= MinExpireTime)
			{
				*_pCommandLine %= "Skipped {}. The classical certificate expires in {} days.\n"_f << SigningCertKey << CTimeSpanConvert(ExpireTime - CTime::fs_NowUTC()).f_GetDays();
				continue;
			}

			if (!AuthorityName.f_IsEmpty() && SigningCertKey.m_Authority != AuthorityName)
				continue;

			TCMap<TCWeakDistributedActor<CSecretsManager>, CStr> SecretManagerDescriptions;

			for (auto &SecretManager : AllSecretManagers)
			{
				auto WeakSecretsManager = SecretManager.m_Actor.f_Weak();
				SecretManagerDescriptions[WeakSecretsManager] = "{}"_f << SecretManager.m_TrustInfo.m_HostInfo;
			}

			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PublicStoreResultsAsync;
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PrivateStoreResultsAsync;

			CStr AuthorityNameCopy = pAuthority->f_GetName();
			CCertificateAndKey AuthorityCertificates{.m_Certificate = pAuthority->m_Certificate, .m_PostQuantumCertificate = pAuthority->m_PostQuantumCertificate};
			auto GenerateResult = co_await fp_GenerateSigningCertCertificate
				(
					fg_Move(AuthorityNameCopy)
					, fg_Move(AuthorityCertificates)
					, pSigningCert->m_PublicKeySetting
					, pSigningCert->f_GetKey().m_Name
				)
				.f_Wrap()
			;
			if (!GenerateResult)
			{
				CStr ErrorDescription = "Cannot reissue the signing certificates for '{}': {}"_f << SigningCertKey << GenerateResult.f_GetExceptionStr();
				DMibLog(Error, "{}", ErrorDescription);
				*_pCommandLine %= "{}\n"_f << ErrorDescription;
				bFailed = true;
				continue;
			}

			auto SigningCertCertificate = fg_Move(*GenerateResult);

			// Managers compare modification times. The reissue must be newer even if the local clock is behind.
			CTime LastModified = fg_Max(CTime::fs_NowUTC(), pSigningCert->m_LastModified + CTimeSpanConvert::fs_CreateSecondSpan(1));

			fp_SigningCert_StoreSecrets
				(
					AllSecretManagers
					, *pAuthority
					, SigningCertKey
					, pSigningCert->m_PublicKeySetting
					, pSigningCert->m_Created
					, LastModified
					, SigningCertCertificate
					, PublicStoreResultsAsync
					, PrivateStoreResultsAsync
				)
			;

			{
				bool bUpToDate = true;
				{
					auto PublicStoreResults = co_await fg_AllDoneWrapped(PublicStoreResultsAsync);
					auto PrivateStoreResults = co_await fg_AllDoneWrapped(PrivateStoreResultsAsync);

					for (auto &StoreResult : PublicStoreResults)
					{
						auto &WeakSecretsManager = PublicStoreResults.fs_GetKey(StoreResult);

						if (!StoreResult)
						{
							CStr ErrorDescription = "Cannot save the reissued certificates on '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							bUpToDate = false;
							continue;
						}

						auto *pPrivateStoreResult = PrivateStoreResults.f_FindEqual(WeakSecretsManager);
						if (pPrivateStoreResult && *pPrivateStoreResult && mp_SecretsManagerSubscription.m_Actors.f_FindEqual(WeakSecretsManager.f_Lock()))
							pSigningCert->m_SecretsManagers[WeakSecretsManager] = LastModified;

						if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Created)
						{
							Auditor.f_Info("Created the certificate record for '{}' during reissue"_f << SigningCertKey);
							*_pCommandLine %= "Created the certificate record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
						else if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Updated)
						{
							Auditor.f_Info("Updated the certificate record for '{}' during reissue"_f << SigningCertKey);
							*_pCommandLine %= "Updated the certificate record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
					}

					for (auto &StoreResult : PrivateStoreResults)
					{
						auto &WeakSecretsManager = PrivateStoreResults.fs_GetKey(StoreResult);

						if (!StoreResult)
						{
							CStr ErrorDescription = "Cannot store the new private keys on '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							bUpToDate = false;
							continue;
						}

						if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Created)
						{
							Auditor.f_Info("Created the private key record for '{}' during reissue"_f << SigningCertKey);
							*_pCommandLine %= "Created the private key record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
						else if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Updated)
						{
							Auditor.f_Info("Updated the private key record for '{}' during reissue"_f << SigningCertKey);
							*_pCommandLine %= "Updated the private key record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
					}
				}

				if (bUpToDate)
					fp_SigningCert_UpdateStatus(*pSigningCert, CDistributedAppSensorReporter::EStatusSeverity_Ok, "OK");
			}
		}

		co_return bFailed ? 1 : 0;
	}
}

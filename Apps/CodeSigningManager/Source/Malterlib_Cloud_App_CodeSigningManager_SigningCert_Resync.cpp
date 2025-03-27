// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>

namespace NMib::NCloud::NCodeSigningManager
{
	TCFuture<uint32> CCodeSigningManagerActor::fp_CommandLine_SigningCertResync(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Auditor = f_Auditor();

		CStr SigningCertName = _Params["SigningCert"].f_String();
		CStr AuthorityName = _Params["Authority"].f_String();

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

			TCMap<TCWeakDistributedActor<CSecretsManager>, CStr> SecretManagerDescriptions;

			for (auto &SecretManager : AllSecretManagers)
			{
				auto WeakSecretsManager = SecretManager.m_Actor.f_Weak();
				SecretManagerDescriptions[WeakSecretsManager] = "{}"_f << SecretManager.m_TrustInfo.m_HostInfo;
			}

			CSigningCertKey SigningCertKeyCopy = SigningCertKey;
			auto CertificateResult = co_await fp_SigningCert_FetchCertificateAndKey(fg_Move(SigningCertKeyCopy)).f_Wrap();
			if
			(
				!CertificateResult || CertificateResult->m_Certificate != pSigningCert->m_Certificate || CertificateResult->m_PostQuantumCertificate != pSigningCert->m_PostQuantumCertificate
			)
			{
				bFailed = true;
				*_pCommandLine %= "{}: {}\n"_f << SigningCertKey << (CertificateResult ? CStr("Certificates changed. Retry synchronization.") : CertificateResult.f_GetExceptionStr());
				continue;
			}

			CCertificateAndKey Certificate = fg_Move(*CertificateResult);

			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PublicStoreResultsAsync;
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PrivateStoreResultsAsync;

			fp_SigningCert_StoreSecrets
				(
					AllSecretManagers
					, *pAuthority
					, SigningCertKey
					, pSigningCert->m_PublicKeySetting
					, pSigningCert->m_Created
					, pSigningCert->m_LastModified
					, Certificate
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
							CStr ErrorDescription = "Cannot copy the signing certificates to '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							bUpToDate = false;
							continue;
						}

						auto *pPrivateStoreResult = PrivateStoreResults.f_FindEqual(WeakSecretsManager);
						if (pPrivateStoreResult && *pPrivateStoreResult && mp_SecretsManagerSubscription.m_Actors.f_FindEqual(WeakSecretsManager.f_Lock()))
							pSigningCert->m_SecretsManagers[WeakSecretsManager] = pSigningCert->m_LastModified;

						if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Created)
						{
							Auditor.f_Info("Created the certificate record for '{}' during synchronization"_f << SigningCertKey);
							*_pCommandLine %= "Created the certificate record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
						else if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Updated)
						{
							Auditor.f_Info("Updated the certificate record for '{}' during synchronization"_f << SigningCertKey);
							*_pCommandLine %= "Updated the certificate record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
					}

					for (auto &StoreResult : PrivateStoreResults)
					{
						auto &WeakSecretsManager = PrivateStoreResults.fs_GetKey(StoreResult);

						if (!StoreResult)
						{
							CStr ErrorDescription = "Cannot copy the private keys to '{}': {}"_f << SecretManagerDescriptions[WeakSecretsManager] << StoreResult.f_GetExceptionStr();

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							bUpToDate = false;
							continue;
						}

						if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Created)
						{
							Auditor.f_Info("Created the private key record for '{}' during synchronization"_f << SigningCertKey);
							*_pCommandLine %= "Created the private key record for '{}' on {}\n"_f << SigningCertKey << SecretManagerDescriptions[WeakSecretsManager];
						}
						else if (StoreResult->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Updated)
						{
							Auditor.f_Info("Updated the private key record for '{}' during synchronization"_f << SigningCertKey);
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

// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>

namespace NMib::NCloud::NCodeSigningManager
{
	TCFuture<uint32> CCodeSigningManagerActor::fp_CommandLine_AuthorityResync(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Auditor = f_Auditor();

		CStr AuthorityName = _Params["Authority"].f_String();

		auto AllSecretManagers = fg_VectorFromContainer(mp_SecretsManagerSubscription.m_Actors);

		TCVector<CStr> Authorities;
		for (auto &Authority : mp_Authorities)
		{
			auto &Name = Authority.f_GetName();
			if (!AuthorityName.f_IsEmpty() && Name != AuthorityName)
				continue;

			Authorities.f_Insert(Name);
		}

		bool bFailed = false;
		if (Authorities.f_IsEmpty() && !AuthorityName.f_IsEmpty())
		{
			*_pCommandLine %= "Unknown certificate authority '{}'\n"_f << AuthorityName;
			bFailed = true;
		}

		for (auto &Name : Authorities)
		{
			CAuthority *pAuthority = nullptr;

			auto OnResume = co_await fg_OnResume
				(
					[&]() -> NException::CExceptionPointer
					{
						if (mp_State.m_bStoppingApp || f_IsDestroyed())
							return DMibErrorInstance("The code signing manager is stopping");

						pAuthority = mp_Authorities.f_FindEqual(Name);

						if (!pAuthority)
							return DMibErrorInstance("Authority '{}' is no longer available"_f << Name);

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

			CCertificateAndKey AuthorityCertificate;
			AuthorityCertificate.m_Certificate = pAuthority->m_Certificate;
			AuthorityCertificate.m_PostQuantumCertificate = pAuthority->m_PostQuantumCertificate;
			auto WithKeys = co_await fp_Authority_FetchPrivateKeys(Name, fg_Move(AuthorityCertificate)).f_Wrap();
			if (!WithKeys)
			{
				CStr ErrorDescription = "Cannot retrieve the private keys for authority '{}': {}"_f << Name << WithKeys.f_GetExceptionStr();
				DMibLog(Error, "{}", ErrorDescription);
				*_pCommandLine %= "{}\n"_f << ErrorDescription;
				bFailed = true;
				continue;
			}

			AuthorityCertificate = fg_Move(*WithKeys);

			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PublicStoreResultsAsync;
			TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> PrivateStoreResultsAsync;

			fp_Authority_StoreSecrets
				(
					AllSecretManagers
					, Name
					, pAuthority->m_PublicKeySetting
					, pAuthority->m_Created
					, pAuthority->m_LastModified
					, AuthorityCertificate
					, PublicStoreResultsAsync
					, PrivateStoreResultsAsync
				)
			;

			{
				bool bUpdated = false;
				{
					auto PublicResults = co_await fg_AllDoneWrapped(PublicStoreResultsAsync);
					auto PrivateResults = co_await fg_AllDoneWrapped(PrivateStoreResultsAsync);

					for (auto &SecretManager : AllSecretManagers)
					{
						auto WeakSecretsManager = SecretManager.m_Actor.f_Weak();
						auto *pPublicResult = PublicResults.f_FindEqual(WeakSecretsManager);
						auto *pPrivateResult = PrivateResults.f_FindEqual(WeakSecretsManager);

						// If the key write fails, the certificate write is skipped. Only the key result contains the original error.
						if (!pPrivateResult || !*pPrivateResult)
						{
							CStr ErrorDescription
								= "Cannot copy the authority keys to '{}': {}"_f
								<< SecretManagerDescriptions[WeakSecretsManager]
								<< (pPrivateResult ? pPrivateResult->f_GetExceptionStr() : CStr("no result returned"))
							;

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							continue;
						}

						if (!pPublicResult || !*pPublicResult)
						{
							CStr ErrorDescription
								= "Cannot copy the authority certificates to '{}': {}"_f
								<< SecretManagerDescriptions[WeakSecretsManager]
								<< (pPublicResult ? pPublicResult->f_GetExceptionStr() : CStr("no result returned"))
							;

							DMibLog(Error, "{}", ErrorDescription);
							*_pCommandLine %= "{}\n"_f << ErrorDescription;
							bFailed = true;
							continue;
						}

						if (mp_SecretsManagerSubscription.m_Actors.f_FindEqual(WeakSecretsManager.f_Lock()))
							pAuthority->m_SecretsManagers[WeakSecretsManager] = pAuthority->m_LastModified;

						bUpdated = true;

						if ((*pPublicResult)->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Created)
						{
							Auditor.f_Info("Created the certificate record for authority '{}'"_f << Name);
							*_pCommandLine %= "Created the certificate record for authority '{}' on {}\n"_f << Name << SecretManagerDescriptions[WeakSecretsManager];
						}
						else if ((*pPublicResult)->m_Flags & CSecretsManager::ESetSecretPropertiesResultFlag_Updated)
						{
							Auditor.f_Info("Updated the certificate record for authority '{}'"_f << Name);
							*_pCommandLine %= "Updated the certificate record for authority '{}' on {}\n"_f << Name << SecretManagerDescriptions[WeakSecretsManager];
						}
					}
				}

				if (bUpdated)
					fp_Authority_UpdateStatus(*pAuthority, CDistributedAppSensorReporter::EStatusSeverity_Ok, "OK");
			}
		}

		co_return bFailed ? 1 : 0;
	}
}

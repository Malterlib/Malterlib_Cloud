// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_CodeSigningManager.h"

namespace NMib::NCloud::NCodeSigningManager
{
	TCFuture<void> CCodeSigningManagerActor::fp_SecretsManagerAdded(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info)
	{
		co_await fp_Authority_SecretsManagerAdded(_SecretsManager, _Info);
		co_await fp_SigningCert_SecretsManagerAdded(_SecretsManager, _Info);

		co_return {};
	}

	TCFuture<void> CCodeSigningManagerActor::fp_SecretsManagerAddedWithRetry(TCDistributedActor<CSecretsManager> _SecretsManager, CTrustedActorInfo _Info)
	{
		auto Result = co_await fp_SecretsManagerAdded(_SecretsManager, _Info).f_Wrap();

		if (Result)
		{
			mp_LastSecretsManagerError.f_Remove(_SecretsManager);

			co_return {};
		}

		auto &LastError = mp_LastSecretsManagerError[_SecretsManager];

		auto Error = Result.f_GetExceptionStr();

		if (Error != LastError)
		{
			DLogWithCategory(Mib/Cloud/CodeSigningManager, Error, "Cannot subscribe to certificate changes on '{}'. Retrying in 10 seconds if connected: {}", _Info.m_HostInfo, Error);
			LastError = Error;
		}

		if (!mp_SecretsManagerSubscription.m_Actors.f_FindEqual(_SecretsManager))
			co_return {};

		if (mp_RetryingSecretsManagers(_SecretsManager).f_WasCreated())
		{
			fg_Timeout(10.0) > [=, this]() -> TCFuture<void>
				{
					mp_RetryingSecretsManagers.f_Remove(_SecretsManager);

					if (!mp_SecretsManagerSubscription.m_Actors.f_FindEqual(_SecretsManager))
						co_return {};

					co_await fp_SecretsManagerAddedWithRetry(_SecretsManager, _Info).f_Wrap() > fg_LogError("SecretsManager", "Cannot retry the certificate subscriptions");

					co_return {};
				}
			;
		}

		co_return {};
	}

	// Publishing the certificate record notifies subscribers, who can immediately request both private keys.
	void CCodeSigningManagerActor::fsp_StoreSecretPair
		(
			TCTrustedActor<CSecretsManager> const &_SecretsManager
			, CSecretsManager::CSecretID const &_PrivateSecretID
			, CSecretsManager::CSecretProperties const &_PrivateProperties
			, CSecretsManager::CSecretID const &_PublicSecretID
			, CSecretsManager::CSecretProperties const &_PublicProperties
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PublicStoreResultsAsync
			, TCFutureMap<TCWeakDistributedActor<CSecretsManager>, CSecretsManager::CSetSecretPropertiesResult> &o_PrivateStoreResultsAsync
		)
	{
		auto WeakSecretsManager = _SecretsManager.m_Actor.f_Weak();

		TCPromiseFuturePair<CSecretsManager::CSetSecretPropertiesResult> PrivateResult;
		fg_Move(PrivateResult.m_Future) > o_PrivateStoreResultsAsync[WeakSecretsManager];

		fg_CallSafe
			(
				[
					SecretsManager = _SecretsManager.m_Actor
					, PrivateSecretID = _PrivateSecretID
					, PrivateProperties = _PrivateProperties
					, PublicSecretID = _PublicSecretID
					, PublicProperties = _PublicProperties
					, PrivatePromise = fg_Move(PrivateResult.m_Promise)
				]
				mutable -> TCFuture<CSecretsManager::CSetSecretPropertiesResult>
				{
					auto PrivateResult = co_await SecretsManager.f_CallActor(&CSecretsManager::f_SetSecretProperties)(fg_Move(PrivateSecretID), fg_Move(PrivateProperties)).f_Wrap();
					bool bStored = !!PrivateResult;
					PrivatePromise.f_SetResult(fg_Move(PrivateResult));

					if (!bStored)
						co_return DMibErrorInstance("Skipped the certificate record because the private key write failed");

					co_return co_await SecretsManager.f_CallActor(&CSecretsManager::f_SetSecretProperties)(fg_Move(PublicSecretID), fg_Move(PublicProperties));
				}
			)
			> o_PublicStoreResultsAsync[WeakSecretsManager]
		;
	}

	TCFuture<void> CCodeSigningManagerActor::fp_SecretsManagerRemoved(TCWeakDistributedActor<CActor> _SecretsManager, CTrustedActorInfo _ActorInfo)
	{
		for (auto &Authority : mp_Authorities)
		{
			Authority.m_SecretsManagers.f_Remove(_SecretsManager);
			if (Authority.m_SecretsManagers.f_IsEmpty())
				fp_Authority_UpdateStatus(Authority, CDistributedAppSensorReporter::EStatusSeverity_Warning, "No connected secrets manager reports this authority");
			else
				fp_Authority_UseRemaining(Authority);
		}
		for (auto &SigningCert : mp_SigningCerts)
		{
			SigningCert.m_SecretsManagers.f_Remove(_SecretsManager);
			if (SigningCert.m_SecretsManagers.f_IsEmpty())
				fp_SigningCert_UpdateStatus(SigningCert, CDistributedAppSensorReporter::EStatusSeverity_Warning, "No connected secrets manager reports this signing certificate");
			else
				fp_SigningCert_UseRemaining(SigningCert);
		}

		mp_LastSecretsManagerError.f_Remove(_SecretsManager);
		mp_RetryingSecretsManagers.f_Remove(_SecretsManager);

		if (auto *pSubscription = mp_SigningCertSubscriptions.f_FindEqual(_SecretsManager))
		{
			(**pSubscription).f_Destroy().f_DiscardResult();
			mp_SigningCertSubscriptions.f_Remove(_SecretsManager);
		}

		if (auto *pSubscription = mp_AuthoritySubscriptions.f_FindEqual(_SecretsManager))
		{
			(**pSubscription).f_Destroy().f_DiscardResult();
			mp_AuthoritySubscriptions.f_Remove(_SecretsManager);
		}

		co_return {};
	}
}

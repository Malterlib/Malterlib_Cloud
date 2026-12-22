// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "Malterlib_Cloud_App_AppManager_Environment.h"

namespace NMib::NCloud::NAppManager
{
	struct [[nodiscard]] CEnvironmentLease
	{
		CEnvironmentLease() = default;
		CEnvironmentLease(CEnvironment &_Environment, umint CEnvironment:: *_pCount);
		CEnvironmentLease(CEnvironmentLease &&_Other);
		CEnvironmentLease(CEnvironmentLease const &_Other) = delete;
		~CEnvironmentLease();

		CEnvironmentLease &operator = (CEnvironmentLease &&_Other);
		CEnvironmentLease &operator = (CEnvironmentLease const &_Other) = delete;

		void f_Release();

	private:
		NStorage::TCSharedPointer<CEnvironment> mp_pEnvironment;
		umint CEnvironment:: *mp_pCount = nullptr;
	};
}

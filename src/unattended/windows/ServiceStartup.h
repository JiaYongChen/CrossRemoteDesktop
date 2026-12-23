#pragma once

#include <windows.h>
#include <winsvc.h>

#include "common/platform/ServiceIdentity.h"

namespace Unattended::ServiceStartup {

// Stable SCM service-specific exit codes consumed by the native installer.
// Never include credentials, key material or registry values.
enum class Failure : DWORD {
    Success = 0,
    Deployment = 4101,
    ControlPipe = 4102,
    Transaction = 4103,
    FrontendPath = 4104,
    FrontendDigest = 4105,
    AccessSettings = 4106,
    StoreDirectory = 4107,
    FormerStoreDirectory = 4108,
    LegacyProfile = 4109,
    SourceMissing = 4110,
    SourceAccess = 4111,
    SourceInvalid = 4112,
    TargetAccess = 4113,
    TargetInvalid = 4114,
    Conflict = 4115,
    IdentityRequired = 4116,
    GenerateCertificate = 4117,
    PublishIdentity = 4118,
    Other = 4119
};

[[nodiscard]] inline SERVICE_STATUS status(DWORD state, Failure failure = Failure::Success)
{
    SERVICE_STATUS result{};
    result.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    result.dwCurrentState = state;
    result.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    if (state == SERVICE_STOPPED && failure != Failure::Success) {
        result.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
        result.dwServiceSpecificExitCode = static_cast<DWORD>(failure);
    }
    result.dwWaitHint = 10000;
    return result;
}

[[nodiscard]] inline Failure identityFailure(ServiceIdentity::State state)
{
    using ServiceIdentity::State;
    switch (state) {
    case State::Ready: return Failure::Success;
    case State::SourceMissing: return Failure::SourceMissing;
    case State::SourceAccess: return Failure::SourceAccess;
    case State::SourceInvalid: return Failure::SourceInvalid;
    case State::TargetAccess: return Failure::TargetAccess;
    case State::TargetInvalid: return Failure::TargetInvalid;
    case State::Conflict: return Failure::Conflict;
    case State::Required: return Failure::IdentityRequired;
    case State::PublishFailed: return Failure::PublishIdentity;
    case State::Missing: break; // Fresh installations generate a certificate.
    }
    return Failure::Other;
}

} // namespace Unattended::ServiceStartup

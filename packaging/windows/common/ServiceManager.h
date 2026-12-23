#pragma once

#include <memory>
#include <string>

#include "Transaction.h"

namespace Native {

// Both directories have been verified and pinned by the file transaction.
struct ServiceInput {
    std::wstring app, root, directoryId, frontendHash, providerHash, contract, fullVersion, releaseVersion;
    std::wstring previousProviderHash;
    bool uninstall = false, managed = false;
    DetailLog log{};
};

class ServiceManager {
public:
    explicit ServiceManager(const ServiceInput&);
    ~ServiceManager();
    void prepare();
    void apply();
    void stopNew();
    void rollback();
    void commit();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Native

#pragma once

#include "libera/core/ControllerManagerBase.hpp"
#include "libera/idn/IdnControllerInfo.hpp"
#include "libera/idn/IdnController.hpp"

#include <memory>
#include <mutex>
#include <unordered_map>

namespace libera::idn {

class IdnManager
    : public core::ControllerManagerBase<IdnControllerInfo,
                                         IdnController> {
public:
    IdnManager();
    ~IdnManager() override;

    std::vector<std::unique_ptr<core::ControllerInfo>> discover() override;

    static core::ControllerManagerRegistry registrar;

private:
    void openIfNeeded();
    std::size_t refreshControllerCount(bool preserveExisting);

    std::shared_ptr<HeliosDac> sdk;
    // Publish the SDK and its indices together. A cached discovery result
    // may refer to a different slot by the time the user selects it.
    std::mutex bindingsMutex;
    std::shared_ptr<HeliosDac> publishedSdk;
    std::unordered_map<std::string, unsigned int> indexByControllerId;
    bool opened = false;
    std::size_t controllerCount = 0;
    std::size_t emptySdkDiagnosticCountdown = 0;
    bool reportedSdkSlotsWithoutResults = false;
    std::unordered_map<unsigned int, unsigned> missedDiscoveriesByIndex;
    std::unordered_map<unsigned int, std::string> stableUnitIdByIndex;
    std::unordered_map<unsigned int, std::string> stableControllerIdByIndex;

    std::string controllerKey(const IdnControllerInfo& info) const override;
    ControllerPtr createController(const IdnControllerInfo& info) override;
    NewControllerDisposition prepareNewController(IdnController& controller,
                                                  const IdnControllerInfo& info) override;
    void prepareExistingController(IdnController& controller,
                                   const IdnControllerInfo& info) override;
    void closeController(const std::string& key, IdnController& controller) override;
    void afterCloseControllers() override;
};

inline core::ControllerManagerRegistry IdnManager::registrar{
    core::ControllerManagerRegistration{
        core::ControllerManagerInfo{
            "libera.builtin.idn",
            std::string(IdnControllerInfo::controllerType()),
            "IDN",
            "Helios IDN network controllers.",
        },
        [] { return std::make_unique<IdnManager>(); },
    }
};

} // namespace libera::idn

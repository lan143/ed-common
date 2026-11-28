#include <storage/littlefs_storage.hpp>

#include "./mqtt/light_command_consumer.h"
#include "./light.h"

bool EDCommon::Automation::Light::init(std::string stateFileName, std::initializer_list<Option> options)
{
    _stateMgr = new EDConfig::DataMgr<LightState>(new EDConfig::StorageLittleFS<LightState>(stateFileName));
    _stateMgr->setDefault([](LightState* state) {});

    if (!_stateMgr->load()) {
        LOGE("init", "failed to load state from file");
    }

    _state = *_stateMgr->getData();

    for (auto& opt : options) {
        opt(_config);
    }

    // initialize timing baselines to boot time so no deadline is ever measured from 0
    _lastHumanDetectTime = _lastManualControlTime = _lastCommandTime = esp_timer_get_time();

    if (_config.hasMQTTSupport) {
        char mqttStateTopic[256] = {0};
        char mqttCommandTopic[256] = {0};

        std::string name = _config.name;
        std::replace(name.begin(), name.end(), ' ', '_');
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
            return std::tolower(c);
        });

        snprintf(mqttStateTopic, 256, "%s/%s/state", _config.topicPrefix.c_str(), name.c_str());
        snprintf(mqttCommandTopic, 256, "%s/%s/set", _config.topicPrefix.c_str(), name.c_str());

        _config.mqttStateTopic = mqttStateTopic;
        _config.mqttCommandTopic = mqttCommandTopic;

        if (_config.hasNightMode) {
            auto commandConsumer = new LightCommandConsumer(this);
            commandConsumer->init(_config.mqttCommandTopic.c_str());
            _config.mqtt->subscribe(commandConsumer);
        }
    }

    if (_config.hasDiscovery && _config.hasMQTTSupport) {
        std::string discoveryObjectID = _config.name;
        std::string controllerName = _config.controllerName;

        std::replace(controllerName.begin(), controllerName.end(), ' ', '_');
        std::transform(controllerName.begin(), controllerName.end(), controllerName.begin(), [](unsigned char c) {
            return std::tolower(c);
        });

        std::replace(discoveryObjectID.begin(), discoveryObjectID.end(), ' ', '_');
        std::transform(discoveryObjectID.begin(), discoveryObjectID.end(), discoveryObjectID.begin(), [](unsigned char c) {
            return std::tolower(c);
        });

        if (_config.hasNightMode) {
            std::string uniqueID = EDUtils::formatString("%s_%s_%s", discoveryObjectID.c_str(), controllerName.c_str(), EDUtils::getChipID());
            std::string name = EDUtils::formatString("%s night mode", _config.name.c_str());

            _config.discoveryMgr->addSwitch(
                _config.device,
                name,
                discoveryObjectID,
                uniqueID
            )
                ->setCommandTemplate("{{ value }}")
                ->setCommandTopic(_config.mqttCommandTopic)
                ->setStateTopic(_config.mqttStateTopic)
                ->setValueTemplate("{{ value }}")
                ->setPayloadOn("true")
                ->setPayloadOff("false")
                ->setStateOn("true")
                ->setStateOff("false");
        }
    }

    return true;
}

void EDCommon::Automation::Light::update()
{
    if ((_lastUpdateTime + 500000) < esp_timer_get_time()) {
        auto isEnabled = _mainLight->isEnabled();
        auto brightness = _mainLight->getBrightness();

        auto now = esp_timer_get_time();

        auto commandAck = _mainLight->lastEnableCommand();

        bool nightWithBack = _backLight != nullptr && _config.hasNightMode && _state.nightMode; // main light is intentionally off in night mode

        // one-time sync with hardware after boot: adopt the read state, send nothing, no manual mode
        if (!_synced) {
            auto src = nightWithBack ? _backLight->isEnabled() : isEnabled;

            if (src.second) {
                _state.enabled = src.first;
                _lastMatchTime = now;
                _synced = true;
            }
        }

        bool hardwareMatch = isEnabled.second && _state.enabled == isEnabled.first;
        if (hardwareMatch) {
            _lastMatchTime = now;
        }

        bool readbackMismatch = isEnabled.second && !nightWithBack && _state.enabled != isEnabled.first;

        bool commandConfirmed = _lastMatchTime >= _lastCommandTime;
        bool ackOk = commandAck.valid && commandAck.success && commandAck.desired == _state.enabled;

        if (!readbackMismatch) {
            _mismatchCount = 0;

            if (hardwareMatch) {
                _enableRetryCount = 0;
            }
        } else if ((now - _lastCommandTime) < 3000000) { // ignore readback shortly after issuing our own command
            _mismatchCount = 0;
        } else if (!commandConfirmed && !ackOk && _enableRetryCount < 20) { // our own command was never confirmed — re-issue it instead of adopting the hardware state
            _mismatchCount = 0;
            _enableRetryCount++;
            _lastCommandTime = now;
            LOGE("update", "light command not confirmed, retrying");
            applyPower();
        } else if (++_mismatchCount >= 6) { // adopt only sustained mismatches (~3s)
            bool external = commandConfirmed || ackOk;
            LOGE("update", "adopting hw state %d, manual=%d", isEnabled.first, external);
            changeStateInternal(isEnabled.first, external);
            _mismatchCount = 0;
            _enableRetryCount = 0;
        }

        if (_backLight != nullptr && (now - _lastCommandTime) > 3000000) {
            auto backAck = _backLight->lastEnableCommand();
            auto en = _backLight->isEnabled();

            bool failed = backAck.valid && !backAck.success && backAck.desired == _state.enabled;
            bool stuckOn = !_state.enabled && en.second && en.first;

            if (failed || stuckOn) {
                if (++_backMismatchCount >= 4) {
                    LOGE("update", "backlight not in desired state, re-applying power");
                    applyPower();
                    _lastCommandTime = now;
                    _backMismatchCount = 0;
                }
            } else {
                _backMismatchCount = 0;
            }
        }

        if (
            !_state.nightMode
            && brightness.second && _state.brightness != brightness.first
        ) {
            _state.brightness = brightness.first;
            updateLight();
            _lastCommandTime = now;
        }

        auto isHumanDetected = _humanDetector->isActive();
        if (isHumanDetected.second && isHumanDetected.first) {
            _lastHumanDetectTime = esp_timer_get_time();
        }

        if (!_state.enabled && _config.lightLevel != nullptr) {
            auto lightLevel = _config.lightLevel->getValue();
            if (lightLevel.second && lightLevel.first < _config.lowLightLevel) {
                _lightLowLevelCount++;
            } else if (lightLevel.second && lightLevel.first >= _config.lowLightLevel * 1.1f) {
                _lightLowLevelCount = 0;
            }
        }

        // enable light if human detected, manual mode isnt active and light level is low
        if (!_manual) {
            if (isHumanDetected.second) {
                if (isHumanDetected.first && (_config.lightLevel == nullptr || (_config.lightLevel != nullptr && _lightLowLevelCount > 120))) {
                    changeStateInternal(true, false);
                } else if (!isHumanDetected.first) {
                    changeStateInternal(false, false);
                }
            }
        }

        _lastUpdateTime = esp_timer_get_time();
    }

    if (
        _manual
        && (
            (_state.enabled && (_lastManualControlTime + 300000000) < esp_timer_get_time()) // manual mode turns off after 5 minutes if the light was turned on manually
            || (!_state.enabled && (_lastHumanDetectTime + 600000000) < esp_timer_get_time()) // manual mode turns off 10 minutes after a person leaves the room and light is disabled
        )
    ) {
        _manual = false;
    }

    bool cmd;
    while (xQueueReceive(_commandQueue, &cmd, 0) == pdTRUE) {
        _state.nightMode = cmd;
        updateLight();
        _lastCommandTime = esp_timer_get_time();
        publishState();
    }

    if ((_lastPublishStateTime + 60000000) < esp_timer_get_time()) {
        publishState();
    }

    if ((_lastStoreStateTime + 51000000) < esp_timer_get_time()) {
        if (_state != *_stateMgr->getData()) {
            _stateMgr->getData()->brightness = _state.brightness;
            _stateMgr->getData()->color = _state.color;
            _stateMgr->getData()->enabled = _state.enabled;
            _stateMgr->getData()->nightMode = _state.nightMode;
            _stateMgr->getData()->temperature = _state.temperature;

            if (!_stateMgr->store()) {
                LOGE("update", "failed to store state to file");
            }
        }

        _lastStoreStateTime = esp_timer_get_time();
    }
}

bool EDCommon::Automation::Light::changeNightModeState(bool enable)
{
    return xQueueSend(_commandQueue, &enable, 0) == pdTRUE;
}

void EDCommon::Automation::Light::publishState()
{
    if (!_config.hasMQTTSupport || _config.mqtt == nullptr) {
        return;
    }

    if (!_config.mqtt->publish(_config.mqttStateTopic.c_str(), _state.nightMode ? "true" : "false", false)) {
        LOGE("changeNightModeState", "failed to publish night mode state");
        return;
    }

    _lastPublishStateTime = esp_timer_get_time();
}

void EDCommon::Automation::Light::changeStateInternal(bool enabled, bool manual)
{
    if (_state.enabled == enabled) {
        return;
    }

    _state.enabled = enabled;
    _manual = manual;

    if (_manual) {
        _lastManualControlTime = esp_timer_get_time();
    }

    updateLight();

    _enableRetryCount = 0;
    _lastCommandTime = esp_timer_get_time();
}

void EDCommon::Automation::Light::updateLight()
{
    if (!_state.enabled) {
        applyPower();
        return;
    }

    if (_config.hasNightMode && _state.nightMode) {
        if (_backLight != nullptr) {
            if (_backLight->hasColorControl()) {
                _backLight->setColor(0xff0000);
            }

            if (_backLight->hasBrightnessControl()) {
                _backLight->setBrightness(10); // 10% of max
            }
        } else {
            if (_mainLight->hasColorControl()) {
                _mainLight->setColor(0xff0000);
            }

            if (_mainLight->hasTemperatureControl()) {
                _mainLight->setTemperature(2700);
            }

            if (_mainLight->hasBrightnessControl()) {
                _mainLight->setBrightness(2); // 2% of max
            }
        }
    } else {
        if (_mainLight->hasTemperatureControl()) {
            _mainLight->setTemperature(_state.temperature);
        }

        if (_mainLight->hasBrightnessControl()) {
            _mainLight->setBrightness(_state.brightness);
        }

        if (_backLight != nullptr) {
            if (_backLight->hasColorControl()) {
                _backLight->setColor(_state.color);
            }

            if (_backLight->hasBrightnessControl()) {
                _backLight->setBrightness(_state.brightness);
            }
        }
    }

    applyPower();
}

void EDCommon::Automation::Light::applyPower()
{
    if (_backLight != nullptr) {
        _mainLight->setState(_config.hasNightMode && !_state.nightMode ? _state.enabled : false);
        _backLight->setState(_state.enabled);
    } else {
        _mainLight->setState(_state.enabled);
    }
}

/*
 * SPDX-FileCopyrightText: Copyright (c) 2024 NVIDIA CORPORATION & AFFILIATES.
 * All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once
#include "data_accessor.hpp"
#include "dbus_accessor.hpp"
#include "device_id.hpp"
#include "event_info.hpp"
#include "log.hpp"

#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/bus.hpp>

#include <stdexcept>
#ifdef EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM
#include <tal.hpp>
#endif

#ifdef EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM
namespace event_tal
{
// Define the function type
using updateMRDFunction =
    std::function<void(std::string deviceName, std::string healthStatus)>;

void updateChassisHealthOnSHM(std::string deviceName, std::string healthStatus)
{
    std::string inventoryObjPath = "/health/chassis/" + deviceName;
    std::string ifaceName = "xyz.openbmc_project.State.Decorator.Health";
    std::string propName = "Health";
    std::vector<uint8_t> smbusData = {};
    nv::sensor_aggregation::DbusVariantType propValue{healthStatus};

    auto timestamp = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    tal::TelemetryAggregator::updateTelemetry(
        inventoryObjPath, ifaceName, propName, smbusData, timestamp, 0,
        propValue);
}

void updateChassisHealthRollupOnSHM(std::string deviceName,
                                    std::string healthStatus)
{
    std::string inventoryObjPath = "/health/chassis/" + deviceName;
    std::string ifaceName = "xyz.openbmc_project.State.Decorator.HealthRollup";
    std::string propName = "HealthRollup";
    std::vector<uint8_t> smbusData = {};
    nv::sensor_aggregation::DbusVariantType propValue{healthStatus};

    auto timestamp = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    tal::TelemetryAggregator::updateTelemetry(
        inventoryObjPath, ifaceName, propName, smbusData, timestamp, 0,
        propValue);
}

void updateSystemHealthOnSHM(std::string deviceName, std::string healthStatus)
{
    std::string inventoryObjPath = "/health/system/" + deviceName;
    std::string ifaceName = "xyz.openbmc_project.State.Decorator.Health";
    std::string propName = "Health";
    std::vector<uint8_t> smbusData = {};
    nv::sensor_aggregation::DbusVariantType propValue{healthStatus};

    auto timestamp = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    tal::TelemetryAggregator::updateTelemetry(
        inventoryObjPath, ifaceName, propName, smbusData, timestamp, 0,
        propValue);
}
void updateSystemHealthRollupOnSHM(std::string deviceName,
                                   std::string healthStatus)
{
    std::string inventoryObjPath = "/health/system/" + deviceName;
    std::string ifaceName = "xyz.openbmc_project.State.Decorator.HealthRollup";
    std::string propName = "HealthRollup";
    std::vector<uint8_t> smbusData = {};
    nv::sensor_aggregation::DbusVariantType propValue{healthStatus};

    auto timestamp = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    tal::TelemetryAggregator::updateTelemetry(
        inventoryObjPath, ifaceName, propName, smbusData, timestamp, 0,
        propValue);
}

class TalHealthMRD
{
  public:
    // System resources published under /health/system, and the rollup devices
    // of managed events without 'rollup_device' if no dat.json file is loaded
    const std::vector<std::string> systemDevices = {SHMEM_SYSTEM_DEVICES};
    // Map that stores devices to its inventory type
    std::map<std::string, updateMRDFunction> deviceToHealthUpdateMap;
    std::map<std::string, updateMRDFunction> deviceToHealthRollupUpdateMap;
    // Static method to get the singleton instance
    static TalHealthMRD& getInstance()
    {
        static TalHealthMRD instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    TalHealthMRD()
    {
        // initializeHealthandHealthMRD();
    }
    TalHealthMRD(const TalHealthMRD&) = delete;
    TalHealthMRD& operator=(const TalHealthMRD&) = delete;

    void initializeSharedMemory(const nlohmann::json& deviceAssociation,
                                const event_info::EventMap& eventMap)
    {
        // step 1 : find all root chassis/system devices from dat.json file, or
        // from 'rollup_device' of event info if no dat.json file is loaded
        if (deviceAssociation.empty())
        {
            addDevicesFromRollup(eventMap);
        }
        for (const auto& [key, value] : deviceAssociation.items())
        {
            bool systemResource = false;
            if (key.find("[Other]") != std::string::npos)
            {
                systemResource = true;
            }

            // Iterate over the array
            for (const auto& item : value)
            {
                addDevice(item.get<std::string>(), systemResource);
            }
        }
        // step 2: initialize shared memory with default health status
        // initialize health for devices
        for (const auto& [device, healthUpdate] : deviceToHealthUpdateMap)
        {
            healthUpdate(device, "OK");
        }
        // initialize healthrollup for devices
        for (const auto& [device, healthRollupUpdate] :
             deviceToHealthRollupUpdateMap)
        {
            healthRollupUpdate(device, "OK");
        }
    }

    void addDevice(const std::string& device, bool systemResource)
    {
        if (systemResource)
        {
            deviceToHealthUpdateMap[device] = updateSystemHealthOnSHM;
            deviceToHealthRollupUpdateMap[device] =
                updateSystemHealthRollupOnSHM;
        }
        else
        {
            deviceToHealthUpdateMap[device] = updateChassisHealthOnSHM;
            deviceToHealthRollupUpdateMap[device] =
                updateChassisHealthRollupOnSHM;
        }
    }

    void addDevicesFromRollup(const event_info::EventMap& eventMap)
    {
        for (const auto& [name, events] : eventMap)
        {
            for (const auto& event : events)
            {
                if (event.rollupDevicePattern.empty() || !event.isManaged())
                {
                    continue;
                }
                std::vector<std::string> devices;
                try
                {
                    devices =
                        device_id::DeviceIdPattern(event.rollupDevicePattern)
                            .values();
                }
                catch (const std::runtime_error& e)
                {
                    logs_err("Invalid rollup_device (%s) of event (%s): %s\n",
                             event.rollupDevicePattern.c_str(),
                             event.errorId.c_str(), e.what());
                    continue;
                }
                for (const auto& device : devices)
                {
                    addDevice(device, false);
                }
            }
        }
        // Added last so that they stay system resources if also listed in
        // 'rollup_device'
        if (systemDevices.empty())
        {
            logs_wrn(
                "No system devices, managed events without 'rollup_device' won't update any device\n");
        }
        for (const auto& device : systemDevices)
        {
            addDevice(device, true);
        }
    }

    // Initialize the MRD health for all supported redfish resources on the
    // platform

    bool deviceToHealthUpdateMapHasKey(const std::string& key) const
    {
        return deviceToHealthUpdateMap.find(key) !=
               deviceToHealthUpdateMap.end();
    }

    bool deviceToHealthRollupUpdateMapHasKey(const std::string& key) const
    {
        return deviceToHealthRollupUpdateMap.find(key) !=
               deviceToHealthRollupUpdateMap.end();
    }

    void updateDeviceHealthAndRollup(std::string deviceName,
                                     std::string healthStatus,
                                     std::string healthRollUpStatus)
    {
        if (deviceToHealthUpdateMapHasKey(deviceName))
        {
            auto& healthUpdate = deviceToHealthUpdateMap[deviceName];
            healthUpdate(deviceName, healthStatus);
        }
        if (deviceToHealthRollupUpdateMapHasKey(deviceName))
        {
            auto& healthRollupUpdate =
                deviceToHealthRollupUpdateMap[deviceName];
            healthRollupUpdate(deviceName, healthRollUpStatus);
        }
    }
};
} // namespace event_tal
#endif

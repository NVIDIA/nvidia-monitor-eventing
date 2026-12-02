/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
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

#include "device_status_handler.hpp"
#include "event_info.hpp"
#include "tal_singleton.hpp"

#include <set>
#include <string>

#include <gtest/gtest.h>

using UpdateFunction = void (*)(std::string, std::string);

namespace
{
event_info::EventNode makeEvent(const std::string& errorId,
                                const std::string& rollupDevicePattern,
                                const std::string& managed)
{
    event_info::EventNode event;
    event.errorId = errorId;
    event.rollupDevicePattern = rollupDevicePattern;
    event.configEventNode = {{"managed", managed}};
    return event;
}

UpdateFunction target(const event_tal::updateMRDFunction& update)
{
    const auto* function = update.target<UpdateFunction>();
    return function != nullptr ? *function : nullptr;
}
} // namespace

TEST(TalHealthMRD, AddDevicesFromRollup)
{
    event_tal::TalHealthMRD mrd;
    const std::set<std::string> systemDevices(mrd.systemDevices.begin(),
                                              mrd.systemDevices.end());

    event_info::EventMap eventMap;
    eventMap["GPU"] = {makeEvent("GPU_ERROR", "GPU_[0-1]", "yes"),
                       makeEvent("GPU_UNMANAGED", "GPU_[2-3]", "no"),
                       makeEvent("GPU_NO_ROLLUP", "", "yes")};
    if (!mrd.systemDevices.empty())
    {
        eventMap["System"] = {
            makeEvent("SYSTEM_ERROR", mrd.systemDevices.front(), "yes")};
    }
    eventMap["Invalid"] = {makeEvent("INVALID_ROLLUP", "GPU_[4-", "yes")};
    auto nullConfig = makeEvent("NULL_CONFIG", "GPU_5", "yes");
    nullConfig.configEventNode = nullptr;
    auto boolManaged = makeEvent("BOOL_MANAGED", "GPU_6", "yes");
    boolManaged.configEventNode = {{"managed", true}};
    eventMap["Config"] = {nullConfig, boolManaged};

    EXPECT_NO_THROW(mrd.addDevicesFromRollup(eventMap));

    std::set<std::string> expectedDevices = systemDevices;
    expectedDevices.insert({"GPU_0", "GPU_1"});
    EXPECT_EQ(mrd.deviceToHealthUpdateMap.size(), expectedDevices.size());
    EXPECT_EQ(mrd.deviceToHealthRollupUpdateMap.size(), expectedDevices.size());

    for (const auto& device : expectedDevices)
    {
        ASSERT_TRUE(mrd.deviceToHealthUpdateMapHasKey(device));
        ASSERT_TRUE(mrd.deviceToHealthRollupUpdateMapHasKey(device));
        const bool isSystem = systemDevices.contains(device);
        EXPECT_EQ(target(mrd.deviceToHealthUpdateMap[device]),
                  isSystem ? &event_tal::updateSystemHealthOnSHM
                           : &event_tal::updateChassisHealthOnSHM);
        EXPECT_EQ(target(mrd.deviceToHealthRollupUpdateMap[device]),
                  isSystem ? &event_tal::updateSystemHealthRollupOnSHM
                           : &event_tal::updateChassisHealthRollupOnSHM);
    }
    if (!systemDevices.contains("GPU_2"))
    {
        EXPECT_FALSE(mrd.deviceToHealthUpdateMapHasKey("GPU_2"));
        EXPECT_FALSE(mrd.deviceToHealthRollupUpdateMapHasKey("GPU_2"));
    }
    if (!systemDevices.contains("GPU_4"))
    {
        EXPECT_FALSE(mrd.deviceToHealthUpdateMapHasKey("GPU_4"));
        EXPECT_FALSE(mrd.deviceToHealthRollupUpdateMapHasKey("GPU_4"));
    }
}

TEST(TalHealthMRD, HasKeyChecksOwnMap)
{
    event_tal::TalHealthMRD mrd;
    mrd.deviceToHealthUpdateMap["GPU_0"] = event_tal::updateChassisHealthOnSHM;
    mrd.deviceToHealthRollupUpdateMap["GPU_1"] =
        event_tal::updateChassisHealthRollupOnSHM;

    EXPECT_TRUE(mrd.deviceToHealthUpdateMapHasKey("GPU_0"));
    EXPECT_FALSE(mrd.deviceToHealthUpdateMapHasKey("GPU_1"));
    EXPECT_TRUE(mrd.deviceToHealthRollupUpdateMapHasKey("GPU_1"));
    EXPECT_FALSE(mrd.deviceToHealthRollupUpdateMapHasKey("GPU_0"));
}

TEST(DeviceStatusHandler, GetRollupDeviceNames)
{
    const auto& systemDevices =
        event_tal::TalHealthMRD::getInstance().systemDevices;
    const nlohmann::json noDat;
    const nlohmann::json dat = {{"GPU_0", {"GPU_0"}},
                                {"[Other]", {"Baseboard_0"}}};

    auto noRollup = makeEvent("NO_ROLLUP", "", "yes");
    noRollup.device = "GPU_1";
    EXPECT_EQ(event_handler::getRollupDeviceNames(noDat, noRollup),
              nlohmann::json(systemDevices));
    EXPECT_EQ(event_handler::getRollupDeviceNames(dat, noRollup),
              nlohmann::json({"Baseboard_0"}));

    noRollup.device = "GPU_0";
    EXPECT_EQ(event_handler::getRollupDeviceNames(dat, noRollup),
              nlohmann::json({"GPU_0"}));

    auto rollup = makeEvent("ROLLUP", "GPU_[0-3]", "yes");
    rollup.deviceTypes = {"GPU_[0-3]"};
    rollup.device = "GPU_2";
    EXPECT_EQ(event_handler::getRollupDeviceNames(noDat, rollup),
              nlohmann::json({"GPU_2"}));

    rollup.device = "CPU_0";
    EXPECT_TRUE(event_handler::getRollupDeviceNames(noDat, rollup).empty());
}

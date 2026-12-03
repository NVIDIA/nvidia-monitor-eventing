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

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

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

#if defined(EVENTING_SERVICE_DEVICE_STATUS_FS) &&                              \
    defined(EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM)
namespace
{
const std::vector<std::string> testDevices = {"UT_GPU_0", "UT_GPU_1",
                                              "UT_GPU_2"};

std::string statusFile(const std::string& device)
{
    return std::string(monevtDeviceStatusFSPath) + "/" + device;
}

nlohmann::json readStatus(const std::string& device)
{
    nlohmann::json j;
    util::file_util::readJsonFile(statusFile(device), j);
    return j;
}

void writeStatus(const std::string& device, const std::string& content)
{
    std::ofstream out(statusFile(device));
    out << content;
    out.close();
    ASSERT_TRUE(out);
}

std::string movedTmpFile()
{
    return std::string(monevtDeviceStatusFSPath) + "/../ut_device_status_moved";
}

// Records the health published to the shared memory for the test devices,
// and removes their device status files
class DeviceStatusTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        std::filesystem::create_directories(monevtDeviceStatusFSPath);
        std::filesystem::remove(movedTmpFile());
        auto& mrd = event_tal::TalHealthMRD::getInstance();
        for (const auto& device : testDevices)
        {
            std::filesystem::remove_all(statusFile(device));
            mrd.deviceToHealthUpdateMap[device] =
                [this](std::string name, std::string health) {
                    published[name].first = health;
                };
            mrd.deviceToHealthRollupUpdateMap[device] =
                [this](std::string name, std::string healthRollup) {
                    published[name].second = healthRollup;
                };
        }
        savedAssociation = eventing::profile::deviceAssociation;
    }

    void TearDown() override
    {
        eventing::profile::deviceAssociation = savedAssociation;
        std::filesystem::remove(movedTmpFile());
        auto& mrd = event_tal::TalHealthMRD::getInstance();
        for (const auto& device : testDevices)
        {
            mrd.deviceToHealthUpdateMap.erase(device);
            mrd.deviceToHealthRollupUpdateMap.erase(device);
            std::filesystem::remove_all(statusFile(device));
        }
    }

    // Run the io_context until the device is published or timeout
    bool runUntilPublished(boost::asio::io_context& io,
                           const std::string& device)
    {
        for (int i = 0; i < 200 && !published.contains(device); i++)
        {
            io.run_for(std::chrono::milliseconds(10));
        }
        return published.contains(device);
    }

    std::map<std::string, std::pair<std::string, std::string>> published;
    nlohmann::json savedAssociation;
};

event_info::EventNode makeStatusEvent(const std::string& severity)
{
    auto event = makeEvent("UT_ERROR", "", "yes");
    event.device = "UT_SOURCE";
    event.messageRegistry.messageId =
        "ResourceEvent.1.0.ResourceErrorsDetected";
    event.messageRegistry.message.severity = severity;
    event.messageRegistry.message.resolution = "None.";
    event.setOriginOfCondition("/redfish/v1/Chassis/UT_SOURCE");
    return event;
}
} // namespace

TEST_F(DeviceStatusTest, ProcessKeepsHighestSeverity)
{
    eventing::profile::deviceAssociation = {{"UT_SOURCE", {"UT_GPU_0"}}};
    event_handler::DeviceStatusHandler handler;

    auto warning = makeStatusEvent("Warning");
    EXPECT_EQ(handler.process(warning), eventing::RcCode::succ);
    EXPECT_EQ(readStatus("UT_GPU_0")["Status"]["Health"], "Warning");

    auto critical = makeStatusEvent("Critical");
    EXPECT_EQ(handler.process(critical), eventing::RcCode::succ);
    auto status = readStatus("UT_GPU_0")["Status"];
    EXPECT_EQ(status["Health"], "Critical");
    EXPECT_EQ(status["HealthRollup"], "Critical");
    ASSERT_EQ(status["Conditions"].size(), 1);
    EXPECT_EQ(status["Conditions"][0]["ErrorId"], "UT_ERROR");
    EXPECT_EQ(status["Conditions"][0]["Device"], "UT_SOURCE");

    // A lower severity event doesn't overwrite the device status
    EXPECT_EQ(handler.process(warning), eventing::RcCode::succ);
    EXPECT_EQ(readStatus("UT_GPU_0")["Status"]["Health"], "Critical");
}

TEST_F(DeviceStatusTest, ProcessSkipsUnmanagedEvent)
{
    eventing::profile::deviceAssociation = {{"UT_SOURCE", {"UT_GPU_0"}}};
    event_handler::DeviceStatusHandler handler;

    auto event = makeStatusEvent("Critical");
    event.configEventNode = {{"managed", "no"}};
    EXPECT_EQ(handler.process(event), eventing::RcCode::succ);
    EXPECT_FALSE(std::filesystem::exists(statusFile("UT_GPU_0")));
}

TEST_F(DeviceStatusTest, ProcessRejectsInvalidSeverity)
{
    eventing::profile::deviceAssociation = {{"UT_SOURCE", {"UT_GPU_0"}}};
    event_handler::DeviceStatusHandler handler;

    auto event = makeStatusEvent("Invalid");
    EXPECT_EQ(handler.process(event), eventing::RcCode::error);
    EXPECT_FALSE(std::filesystem::exists(statusFile("UT_GPU_0")));
}

TEST_F(DeviceStatusTest, ProcessContinuesAfterFailedTarget)
{
    eventing::profile::deviceAssociation = {
        {"UT_SOURCE", {"UT_GPU_0", "UT_GPU_1", "UT_GPU_2"}}};
    // A directory in place of the file fails the update of UT_GPU_1
    std::filesystem::create_directory(statusFile("UT_GPU_1"));
    event_handler::DeviceStatusHandler handler;

    auto event = makeStatusEvent("Critical");
    EXPECT_EQ(handler.process(event), eventing::RcCode::error);
    EXPECT_EQ(readStatus("UT_GPU_0")["Status"]["Health"], "Critical");
    EXPECT_EQ(readStatus("UT_GPU_2")["Status"]["Health"], "Critical");
}

TEST_F(DeviceStatusTest, PublishAllPublishesValidStatusFiles)
{
    writeStatus("UT_GPU_0",
                R"({"Status":{"Health":"Critical","HealthRollup":"Warning"}})");
    writeStatus("UT_GPU_1", R"({"Status":{"Health":"Warning"}})");
    writeStatus("UT_GPU_2", "{not json");

    boost::asio::io_context io;
    event_handler::DeviceStatusPublisher publisher(io);
    publisher.publishAll();

    EXPECT_EQ(published["UT_GPU_0"],
              std::make_pair(std::string("Critical"), std::string("Warning")));
    // HealthRollup falls back to Health
    EXPECT_EQ(published["UT_GPU_1"],
              std::make_pair(std::string("Warning"), std::string("Warning")));
    EXPECT_FALSE(published.contains("UT_GPU_2"));
}

TEST_F(DeviceStatusTest, PublisherPublishesWrittenAndMovedFiles)
{
    writeStatus("UT_GPU_0", R"({"Status":{"Health":"OK"}})");

    boost::asio::io_context io;
    event_handler::DeviceStatusPublisher publisher(io);
    // Existing files are published on start
    publisher.start();
    EXPECT_EQ(published["UT_GPU_0"].first, "OK");
    published.clear();

    // Written in place: IN_CLOSE_WRITE
    writeStatus("UT_GPU_0", R"({"Status":{"Health":"Critical"}})");
    ASSERT_TRUE(runUntilPublished(io, "UT_GPU_0"));
    EXPECT_EQ(published["UT_GPU_0"].first, "Critical");

    // Moved into the directory: IN_MOVED_TO
    const std::string tmpFile = movedTmpFile();
    std::ofstream out(tmpFile);
    out << R"({"Status":{"Health":"Warning"}})";
    out.close();
    ASSERT_TRUE(out);
    ASSERT_EQ(std::rename(tmpFile.c_str(), statusFile("UT_GPU_1").c_str()), 0);
    ASSERT_TRUE(runUntilPublished(io, "UT_GPU_1"));
    EXPECT_EQ(published["UT_GPU_1"].first, "Warning");

    // An invalid status is not published; a subsequent valid write orders the
    // check without waiting for a timeout
    published.clear();
    writeStatus("UT_GPU_2", "{not json");
    writeStatus("UT_GPU_0", R"({"Status":{"Health":"Warning"}})");
    ASSERT_TRUE(runUntilPublished(io, "UT_GPU_0"));
    EXPECT_EQ(published["UT_GPU_0"].first, "Warning");
    EXPECT_FALSE(published.contains("UT_GPU_2"));
}
#endif

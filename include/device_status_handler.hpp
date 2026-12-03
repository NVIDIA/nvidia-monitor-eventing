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

#include "common.hpp"
#include "data_accessor.hpp"
#include "dbus_accessor.hpp"
#include "device_id.hpp"
#include "event_handler.hpp"
#include "event_info.hpp"
#include "tal_singleton.hpp"
#include "util.hpp"

#include <boost/algorithm/string.hpp>
#include <nlohmann/json.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/exception.hpp>

#if defined(EVENTING_SERVICE_DEVICE_STATUS_FS) &&                              \
    defined(EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM)
#include <sys/inotify.h>
#include <unistd.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/steady_timer.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iterator>
#include <string>

namespace event_handler
{

inline bool isSeverity(const std::string& s)
{
    return std::find(std::begin(util::Severity::severityLookup),
                     std::end(util::Severity::severityLookup), s) !=
           std::end(util::Severity::severityLookup);
}

inline bool isSeverity(const nlohmann::json& j)
{
    return j.is_string() && isSeverity(j.get<std::string>());
}

/**
 * @brief Get Status.Health and Status.HealthRollup from devinfofs json
 *
 * @return true if the json holds a valid status
 */
inline bool getDeviceStatus(const nlohmann::json& j, std::string& health,
                            std::string& healthRollup)
{
    static const nlohmann::json::json_pointer healthPtr("/Status/Health");
    static const nlohmann::json::json_pointer rollupPtr("/Status/HealthRollup");
    if (!j.contains(healthPtr) || !isSeverity(j[healthPtr]))
    {
        return false;
    }
    health = j[healthPtr].get<std::string>();
    healthRollup = (j.contains(rollupPtr) && isSeverity(j[rollupPtr]))
                       ? j[rollupPtr].get<std::string>()
                       : health;
    return true;
}

nlohmann::json lookupRollupDeviceId(const nlohmann::json& deviceAssociation,
                                    const std::string& deviceId)
{
    const char* const device = deviceId.c_str();
    logs_dbg("Entry lookupRollupDeviceId for deviceId(%s).\n", device);
    auto j = deviceAssociation.find(deviceId);
    if (j != deviceAssociation.end())
    {
        // Found rollup device for deviceId
        logs_dbg("dev(%s)'s rollup dev(%s) found in dat.\n", device,
                 j->dump().c_str());
        return *j;
    }
    else
    {
        logs_dbg("dev(%s) not found in dat, trying [Other] field.\n", device);
        // If deviceId not found in the list, use "[Other]" field info.
        auto jOther = deviceAssociation.find("[Other]");
        if (jOther != deviceAssociation.end())
        {
            // Found rollup device in [Other]
            logs_dbg("[Other] rollup dev: (%s).\n", jOther->dump().c_str());
            return *jOther;
        }
        else
        {
            logs_err("No [Other] field either, it's a problem!\n");
            // If no "[Other]" either, return nothing.
            return nlohmann::json::array();
        }
    }
}

/**
 * @brief Get rollup device from event's rollupDevicePattern and device type.
 *
 */
inline nlohmann::json getRollupDeviceEntry(const event_info::EventNode& event)
{
    if (event.rollupDevicePattern.empty() || event.deviceTypes.empty())
    {
        return nlohmann::json::array();
    }
    device_id::DeviceIdPattern deviceTypePattern(event.getMainDeviceType());
    std::vector<device_id::PatternIndex> indexes =
        deviceTypePattern.match(event.device);
    if (indexes.empty())
    {
        return nlohmann::json::array();
    }
    device_id::DeviceIdPattern rollupPattern(event.rollupDevicePattern);
    std::vector<std::string> rollupNames = rollupPattern.evalAll(indexes[0]);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& name : rollupNames)
    {
        arr.push_back(name);
    }
    return arr;
}

/**
 * @brief Get rollup devices of an event from dat.json, or from its
 * 'rollup_device' if no dat.json file is loaded. Without both, the system
 * devices defined by SHMEM_SYSTEM_DEVICES are used.
 *
 */
inline nlohmann::json getRollupDeviceNames(
    const nlohmann::json& deviceAssociation, const event_info::EventNode& event)
{
    const char* const device = event.device.c_str();
#ifdef EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM
    if (deviceAssociation.empty() && event.rollupDevicePattern.empty())
    {
        const auto& systemDevices =
            event_tal::TalHealthMRD::getInstance().systemDevices;
        logs_dbg("dev(%s) rollup to system devices: %s.\n", device,
                 nlohmann::json(systemDevices).dump().c_str());
        return systemDevices;
    }
#endif
    nlohmann::json names = nlohmann::json::array();
    if (!deviceAssociation.empty())
    {
        names = lookupRollupDeviceId(deviceAssociation, event.device);
    }
    if (names.empty() && !event.rollupDevicePattern.empty())
    {
        names = getRollupDeviceEntry(event);
        if (!names.empty())
        {
            logs_dbg("dev(%s) rollup from pattern: %s.\n", device,
                     names.dump().c_str());
        }
    }
    return names;
}

/**
 * @brief A class for update device status into devinfofs.
 *
 */
class DeviceStatusHandler : public EventHandler
{
  public:
    DeviceStatusHandler(const std::string& name = __PRETTY_FUNCTION__) :
        EventHandler(name)
    {}

    ~DeviceStatusHandler() {};

  public:
    /**
     * @brief Read current device status and update into devinfofs,
     * based on first & highest-severity event.
     *
     * @param event
     * @return eventing::RcCode
     */
    eventing::RcCode process(
        [[maybe_unused]] event_info::EventNode& event) override
    {
        const char* const device = event.device.c_str();
        const char* const errorId = event.errorId.c_str();

        log_dbg("Entry process (%s:%s)\n", device, errorId);

        if (!event.isManaged())
        {
            log_dbg("Event (%s) is unmanaged, no health rollup.\n",
                    event.errorId.c_str());
            return eventing::RcCode::succ;
        }

        if (!isSeverity(event.messageRegistry.message.severity))
        {
            log_err("(%s)Invalid severity (%s), no health rollup.\n", errorId,
                    event.messageRegistry.message.severity.c_str());
            return eventing::RcCode::error;
        }

        log_dbg("(%s)Needs DeviceStatus evaluation.\n", errorId);
        nlohmann::json names =
            getRollupDeviceNames(eventing::profile::deviceAssociation, event);
        auto result = eventing::RcCode::succ;
        // names is an array of strings
        for (auto& jName : names)
        {
            std::string name = "";
            try
            {
                name = jName.get<std::string>();
            }
            catch (nlohmann::json::exception& e)
            {
                name = "";
                log_err("(%s)Incorrect format of rollup device name in list!\n",
                        errorId);
                log_err("nlohmann exception: %s.\n", e.what());
            }

            if (name.empty())
            {
                log_wrn("This rollup device name is invalid (%s).\n",
                        jName.dump().c_str());
                continue;
            }

            nlohmann::json j;

            j["Status"]["Health"] = event.messageRegistry.message.severity;
            j["Status"]["HealthRollup"] = j["Status"]["Health"];
            j["Status"]["Conditions"] = json::array();

            nlohmann::json jCond;

            std::vector<std::string> tokens;
            boost::algorithm::split(tokens, event.getStringMessageArgs(),
                                    [](char c) { return c == ','; });
            for (auto& token : tokens)
            {
                boost::algorithm::trim(token);
            }
            jCond["MessageArgs"] = nlohmann::json(tokens);

            jCond["MessageId"] = event.getMessageId();
            jCond["OriginOfCondition"] = *event.getOriginOfCondition();
            jCond["Resolution"] = event.messageRegistry.message.resolution;
            jCond["Severity"] = event.messageRegistry.message.severity;
            jCond["Timestamp"] = getTimestamp();
            jCond["Device"] = event.device;
            jCond["ErrorId"] = event.errorId;

            j["Status"]["Conditions"].push_back(jCond);

            log_dbg("json(%s): %s.\n", errorId, j.dump().c_str());

            std::error_code fsEc;
            std::filesystem::create_directories(monevtDeviceStatusFSPath, fsEc);
            if (fsEc)
            {
                log_err("Create %s failed: %s!\n", monevtDeviceStatusFSPath,
                        fsEc.message().c_str());
                result = eventing::RcCode::error;
                continue;
            }

            std::string filePath =
                monevtDeviceStatusFSPath + std::string("/") + name;

            log_dbg("DevInfoFS path for device(%s): %s.\n", name.c_str(),
                    filePath.c_str());

            // Compare with the current device status and write back under
            // one file lock, the file may be written by other threads or by
            // standalone mode processes.
            bool updated = false;
            int rc = util::file_util::updateJsonFile(
                filePath, [&](nlohmann::json& current) {
                    std::string health;
                    std::string healthRollup;
                    if (getDeviceStatus(current, health, healthRollup) &&
                        util::Severity(health) >
                            event.messageRegistry.message.severity)
                    {
                        return false;
                    }
                    current = j;
                    updated = true;
                    return true;
                });

            if (rc != 0)
            {
                log_err("Save device (%s) status failed, rc = %d!\n",
                        name.c_str(), rc);
                result = eventing::RcCode::error;
                continue;
            }

            if (!updated)
            {
                log_dbg(
                    "Lower severity event(%s), no need to update status of (%s).\n",
                    errorId, name.c_str());
                continue;
            }

            log_dbg("Save device (%s) status done.\n", name.c_str());
        }
        return result;
    }

    /**
     * @brief Get current time and output as Redfish time
     *
     * @return std::string
     */
    std::string getTimestamp()
    {
        auto now = std::chrono::system_clock::now();
        std::time_t now_t = std::chrono::system_clock::to_time_t(now);
        std::tm now_tm = {};
        gmtime_r(&now_t, &now_tm);

        std::stringstream ss;
        ss << std::put_time(&now_tm, "%Y-%m-%dT%H:%M:%SZ");

        return ss.str();
    }
};

#if defined(EVENTING_SERVICE_DEVICE_STATUS_FS) &&                              \
    defined(EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM)
/**
 * @brief Watch devinfofs and publish device status written by any process,
 * the daemon or standalone mode, to the shared memory. It is the only writer
 * of device health to the shared memory.
 *
 * It must be used and destroyed on the thread running the io_context, and
 * destroyed only after the io_context stops running.
 */
class DeviceStatusPublisher
{
  public:
    explicit DeviceStatusPublisher(boost::asio::io_context& io) :
        _stream(io), _retryTimer(io)
    {}

    DeviceStatusPublisher(const DeviceStatusPublisher&) = delete;
    DeviceStatusPublisher& operator=(const DeviceStatusPublisher&) = delete;
    DeviceStatusPublisher(DeviceStatusPublisher&&) = delete;
    DeviceStatusPublisher& operator=(DeviceStatusPublisher&&) = delete;

    /**
     * @brief Start watching devinfofs and publish all devices of it, called
     * after the shared memory is initialized. If the watch fails, it's retried
     * until it succeeds.
     */
    void start()
    {
        recover();
    }

    /**
     * @brief Publish all devices of devinfofs, called after the shared memory
     * is initialized.
     */
    void publishAll()
    {
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::directory_iterator(monevtDeviceStatusFSPath, ec))
        {
            if (entry.is_regular_file(ec))
            {
                publishDevice(entry.path().filename().string());
            }
        }
    }

  private:
    static constexpr std::chrono::seconds retryInterval{10};

    /**
     * @brief Watch devinfofs with a new inotify instance and publish all
     * devices, the updates while not watching are missed. Retry later on
     * failure.
     */
    void recover()
    {
        _retryTimer.cancel();
        boost::system::error_code ec;
        _stream.close(ec);
        if (!open())
        {
            _retryTimer.expires_after(retryInterval);
            _retryTimer.async_wait([this](const boost::system::error_code& ec) {
                if (!ec)
                {
                    recover();
                }
            });
            return;
        }
        publishAll();
    }

    bool open()
    {
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0)
        {
            logs_err("inotify_init1 failed, errno = %d!\n", errno);
            return false;
        }
        std::error_code fsEc;
        std::filesystem::create_directories(monevtDeviceStatusFSPath, fsEc);
        if (fsEc)
        {
            logs_err("Create %s failed: %s!\n", monevtDeviceStatusFSPath,
                     fsEc.message().c_str());
        }
        if (inotify_add_watch(fd, monevtDeviceStatusFSPath,
                              IN_CLOSE_WRITE | IN_MOVED_TO) < 0)
        {
            logs_err("inotify_add_watch on %s failed, errno = %d!\n",
                     monevtDeviceStatusFSPath, errno);
            close(fd);
            return false;
        }
        boost::system::error_code ec;
        _stream.assign(fd, ec);
        if (ec)
        {
            logs_err("Assign device status inotify fd failed: %s\n",
                     ec.message().c_str());
            close(fd);
            return false;
        }
        watch();
        return true;
    }

    void watch()
    {
        _stream.async_read_some(
            boost::asio::buffer(_buffer),
            std::bind_front(&DeviceStatusPublisher::onRead, this));
    }

    void onRead(const boost::system::error_code& ec, std::size_t length)
    {
        if (ec == boost::asio::error::operation_aborted)
        {
            return;
        }
        if (ec)
        {
            logs_err("Read device status events failed: %s\n",
                     ec.message().c_str());
            recover();
            return;
        }
        if (!handleEvents(length))
        {
            recover();
            return;
        }
        watch();
    }

    /**
     * @brief Publish the devices of the events
     *
     * @return true - still watching; false - the watch is lost
     */
    bool handleEvents(std::size_t length)
    {
        std::size_t offset = 0;
        while (offset + sizeof(inotify_event) <= length)
        {
            const auto* ev =
                reinterpret_cast<const inotify_event*>(_buffer.data() + offset);
            const std::size_t remaining =
                length - offset - sizeof(inotify_event);
            if (ev->len > remaining)
            {
                return false;
            }
            offset += sizeof(inotify_event) + ev->len;
            // Events are dropped, the IN_IGNORED of a removed directory may be
            // one of them
            if (ev->mask & IN_Q_OVERFLOW)
            {
                return false;
            }
            // The directory is removed, watch the recreated one
            if (ev->mask & IN_IGNORED)
            {
                return false;
            }
            if ((ev->mask & IN_ISDIR) || ev->len == 0)
            {
                continue;
            }
            const std::size_t nameLen = strnlen(ev->name, ev->len);
            if (nameLen == 0)
            {
                continue;
            }
            publishDevice(std::string(ev->name, nameLen));
        }
        return true;
    }

    void publishDevice(const std::string& name)
    {
        nlohmann::json j;
        std::string health;
        std::string healthRollup;
        if (!util::file_util::readJsonFile(
                monevtDeviceStatusFSPath + std::string("/") + name, j) ||
            !getDeviceStatus(j, health, healthRollup))
        {
            logs_dbg("No valid device status of (%s) to publish.\n",
                     name.c_str());
            return;
        }
        event_tal::TalHealthMRD::getInstance().updateDeviceHealthAndRollup(
            name, health, healthRollup);
    }

    boost::asio::posix::stream_descriptor _stream;
    boost::asio::steady_timer _retryTimer;
    alignas(inotify_event) std::array<char, 4096> _buffer;
};
#endif

} // namespace event_handler

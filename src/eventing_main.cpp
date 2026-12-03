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

#include "eventing_main.hpp"

#include "cmd_line.hpp"
#include "common.hpp"
#include "dat_traverse.hpp"
#include "device_status_handler.hpp"
#include "diagnostics.hpp"
#include "event_detection.hpp"
#include "event_info.hpp"
#include "event_instantiator.hpp"
#include "message_composer.hpp"
#include "pc_event.hpp"
#include "selftest.hpp"
#include "standalone_qualifier.hpp"
#include "tal_singleton.hpp"
#include "threadpool_manager.hpp"
#include "util.hpp"

#include <unistd.h>

#include <boost/container/flat_map.hpp>
#include <nlohmann/json.hpp>
#include <phosphor-logging/log.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <tal.hpp>

#include <fstream>
#include <iostream>
#include <map>
#include <queue>
#include <string>
#include <vector>

using namespace std;
using namespace phosphor::logging;

const auto APPNAME = "monitor-eventingd";
const auto APPVER = "0.1";
/** the presence of this file says it is not the first time it runs **/
const auto HMC_BOOTUP_TMP_FILE = "/tmp/hmc_up";

/**
 * @brief RETRY_DBUS_INFO_COUNTER and RETRY_SLEEP are used to wait for other
 *        services populate their data on DBus
 */
constexpr int RETRY_DBUS_INFO_COUNTER = 60;
constexpr int RETRY_SLEEP = 5;

#ifndef DEFAULT_RUNNING_THREAD_LIMIT
#define DEFAULT_RUNNING_THREAD_LIMIT 3
#endif

// DEFAULT_TOTAL_THREAD_LIMIT must be greater than
// DEFAULT_RUNNING_THREAD_LIMIT if you want to allow blocking until
// a slot is free. If they are equal, thread creation at the limit
// will immediately fail.
#ifndef DEFAULT_TOTAL_THREAD_LIMIT
#define DEFAULT_TOTAL_THREAD_LIMIT 4
#endif

namespace eventing
{

namespace profile
{

event_info::EventMap eventMap;
event_info::PropertyFilterSet propertyFilterSet;
event_info::EventTriggerView eventTriggerView;
event_info::EventAccessorView eventAccessorView;
event_info::EventRecoveryView eventRecoveryView;
std::map<std::string, dat_traverse::Device> datMap;
nlohmann::json deviceAssociation;
} // namespace profile

struct Configuration
{
    bool helpOptSet = false;
    bool diagnosticsModeOptSet = false;
    std::string dat;
    std::string event;
    int running_thread_limit = DEFAULT_RUNNING_THREAD_LIMIT;
    int total_thread_limit = DEFAULT_TOTAL_THREAD_LIMIT;
    bool standaloneMode = false;
    std::string errorId;
    std::string deviceId;
    std::string msgArg2;
};

Configuration configuration;

int loadDAT(cmd_line::ArgFuncParamType params)
{
    if (params[0].size() == 0)
    {
        logs_dbg("Need a parameter!\n");
        return -1;
    }

    ifstream f(params[0]);
    if (!f.is_open())
    {
        logs_err("DAT file (%s) not found, rollup devices will be taken from "
                 "'rollup_device' in event info.\n",
                 params[0].c_str());
        return 0;
    }

    configuration.dat = params[0];

    try
    {
        f >> profile::deviceAssociation;
        f.close();
    }
    catch (exception& e)
    {
        f.close();
        throw std::runtime_error("Load JSON from (" + params[0] + ") failed!");
    }

    // dat_traverse::Device::printTree(profile::datMap);

    return 0;
}

int loadEvents(cmd_line::ArgFuncParamType params)
{
    if (params[0].size() == 0)
    {
        logs_dbg("Need a parameter!\n");
        return -1;
    }

    ifstream f(params[0]);
    if (!f.is_open())
    {
        throw std::runtime_error("File (" + params[0] + ") not found!");
    }

    configuration.event = params[0];

    return 0;
}

int setLogLevel(cmd_line::ArgFuncParamType params)
{
    int newLvl = std::stoi(params[0]);

    if (newLvl < 0 || newLvl > 5)
    {
        throw std::runtime_error("Level of our range[0-4]!");
    }

    log_set_level(newLvl);

    return 0;
}

int setLogFile(cmd_line::ArgFuncParamType params)
{
    if (!params[0].size())
    {
        throw std::runtime_error("Need a file name!");
    }

    log_set_file(params[0].c_str());

    return 0;
}

int setDbusDelay(cmd_line::ArgFuncParamType params)
{
    int delay = std::stoi(params[0]);
    if (delay < 0)
    {
        throw std::runtime_error("Dbus delay cannot be lesser than 0");
    }
    dbus::defaultDbusDelayer.setDelayTime(std::chrono::milliseconds(delay));
    return 0;
}

int setRunningThreadLimit(cmd_line::ArgFuncParamType params)
{
    int threads = std::stoi(params[0]);
    if (threads <= 0)
    {
        throw std::runtime_error("Event thread count cannot be less than 1");
    }
    configuration.running_thread_limit = threads;
    return 0;
}

int setTotalThreadLimit(cmd_line::ArgFuncParamType params)
{
    int threads = std::stoi(params[0]);
    if (threads <= 0)
    {
        throw std::runtime_error("Event thread count cannot be less than 1");
    }
    configuration.total_thread_limit = threads;
    return 0;
}

static cmd_line::CmdLineArgs cmdLineArgs = {
    {"-h", "--help", cmd_line::OptFlag::none, "", cmd_line::ActFlag::exclusive,
     "This help.",
     []([[maybe_unused]] cmd_line::ArgFuncParamType params) -> int {
         configuration.helpOptSet = true;
         return 0;
     }},
    {"-d", "--dat", cmd_line::OptFlag::overwrite, "<file>",
     cmd_line::ActFlag::normal,
     "Device Association Tree filename (optional). If omitted or not "
     "found, rollup devices are taken from 'rollup_device' in event info.",
     loadDAT},
    {"-e", "--event-info", cmd_line::OptFlag::overwrite, "<file>",
     cmd_line::ActFlag::mandatory, "Event Info List filename.", loadEvents},
    {"-l", "--log-level", cmd_line::OptFlag::overwrite, "<level>",
     cmd_line::ActFlag::normal, "Debug Log Level [0-4].", setLogLevel},
    {"-L", "--debug-file", cmd_line::OptFlag::overwrite, "<file>",
     cmd_line::ActFlag::normal, "Debug Log file. Use stdout if omitted.",
     setLogFile},
    {"-s", "--dbus-space", cmd_line::OptFlag::overwrite, "<num>",
     cmd_line::ActFlag::normal,
     "Minimal amount of time (in ms) between dbus calls"
     " (from the finish of the last one to the start of the current)",
     setDbusDelay},
    {"-t", "--running-threads", cmd_line::OptFlag::overwrite, "<num>",
     cmd_line::ActFlag::normal,
     "Maximum number of simultaneous running event handling threads",
     setRunningThreadLimit},
    {"-T", "--total-threads", cmd_line::OptFlag::overwrite, "<num>",
     cmd_line::ActFlag::normal,
     "Maximum number of simultaneous running + queued event handling threads",
     setTotalThreadLimit},
    {"-D", "--diagnostics-mode", cmd_line::OptFlag::none, "",
     cmd_line::ActFlag::normal,
     "Run in diagnostics mode. This performs a series of tests logging "
     "the carried work to stderr and printing the results in json form to stdout, "
     "then the program quits. "
     "Must be accompanied by all the other typical options "
     "(in particular the specification of DAT and event info files)",
     []([[maybe_unused]] cmd_line::ArgFuncParamType params) -> int {
         configuration.diagnosticsModeOptSet = true;
         return 0;
     }},
    {"-S", "--standalone", cmd_line::OptFlag::none, "",
     cmd_line::ActFlag::normal, "Run in standalone mode",
     []([[maybe_unused]] cmd_line::ArgFuncParamType params) -> int {
         configuration.standaloneMode = true;
         return 0;
     }},
    {"--error-id", "", cmd_line::OptFlag::overwrite, "<error_id>",
     cmd_line::ActFlag::normal, "Error ID to process in standalone mode",
     [](cmd_line::ArgFuncParamType params) -> int {
         configuration.errorId = params[0];
         return 0;
     }},
    {"--device-id", "", cmd_line::OptFlag::overwrite, "<device_id>",
     cmd_line::ActFlag::normal, "Device ID to process in standalone mode",
     [](cmd_line::ArgFuncParamType params) -> int {
         configuration.deviceId = params[0];
         return 0;
     }},
    {"--msg-arg2", "", cmd_line::OptFlag::overwrite, "<message>",
     cmd_line::ActFlag::normal,
     "Override message_arg2 for Redfish event in standalone mode",
     [](cmd_line::ArgFuncParamType params) -> int {
         configuration.msgArg2 = params[0];
         return 0;
     }}};

int showHelp()
{
    cout << "NVIDIA Active Monitoring & Logging Service, ver = " << APPVER
         << "\n";
    cout << "<usage>\n";
    cout << "  ./" << APPNAME << " [options]\n";
    cout << "\n";
    cout << "options:\n";
    cout << cmd_line::CmdLine::showHelp(cmdLineArgs);
    cout << "\n";
    return 0;
}

// sd_bus* bus = nullptr;

} // namespace eventing

void startWorkerThread(std::shared_ptr<boost::asio::io_context> io)
{
    auto thread = std::make_unique<std::thread>([io]() {
        logs_err("Creating worker thread\n");
        event_detection::EventDetection::workerThreadMainLoop();
        // the main loop exited for whatever reason, so
        // queue a task to the main thread to restart the worker thread
        logs_err(
            "worker thread event loop exited unexpectedly, restarting it\n");
        boost::asio::post(*io, [io]() { startWorkerThread(io); });
    });
    thread->detach();
}

#ifdef EVENTING_FEATURE_ONLY
/**
 * @brief Runs the BootUp Event detection on a separated Thread
 *
 * @param eventDetection
 */
void bootUpEventsDetection(event_detection::EventDetection& eventDetection)
{
    auto thread = std::make_unique<std::thread>([eventDetection]() mutable {
        logs_wrn("started bootup eventing detection \n");
        ThreadpoolGuard guard(event_detection::threadpoolManager.get());
        if (!guard.was_successful())
        {
            // the threadpool has reached the max queued tasks limit,
            // don't run this event thread
            logs_err(
                "Thread pool over maxTotal tasks limit, exiting bootup eventing thread\n");
            return;
        }
        eventDetection.bootUpEventsDetection();
    });

    if (thread != nullptr)
    {
        thread->detach();
    }
    else
    {
        logs_err("Create thread to process event failed!\n");
    }
}
#endif // EVENTING_FEATURE_ONLY

/**
 * @brief isHmcBootup() checks if it is running by the first time after a boot
 *        Is Bootup (first time it runs) when HMC_BOOTUP_TMP_FILE does not exist
 *        If it is Bootup the file HMC_BOOTUP_TMP_FILE is created
 * @return true if it is Bootup, otherwise false
 *
 * @sa HMC_BOOTUP_TMP_FILE
 */
bool isHmcBootup()
{
    std::ifstream infile(HMC_BOOTUP_TMP_FILE);
    if (infile.good())
    {
        return false;
    }
    std::ofstream outfile(HMC_BOOTUP_TMP_FILE);
    outfile.close();
    return true;
}

////////////////////////////////////////////////////////////////////////////////
/**
 * @brief Service Entry Point
 */
int main(int argc, char* argv[])
{
    int rc = 0;
    logger.setLevel(DEF_DBG_LEVEL);
    logs_info("Default log level: %d. Current log level: %d\n", DEF_DBG_LEVEL,
              getLogLevel(logger.getLevel()));

#ifdef EVENTING_FEATURE_ONLY
    logs_err("Eventing only feature is on\n");
#endif // EVENTING_FEATURE_ONLY

#ifdef EVENTING_SERVICE_NO_DEVICE_HEALTH
    logs_err("Device Health will be managed by Device Health service "
             "instead of eventing service\n");
#endif // EVENTING_SERVICE_NO_DEVICE_HEALTH

#ifdef EVENTING_SERVICE_DEVICE_STATUS_FS

#ifdef EVENTING_SERVICE_NO_DEVICE_HEALTH
#error "Conflicts! Please set -Ddevice_health_service=disabled!"
#endif
    logs_err("Device Health from FS feature enabled.\n");
#endif // EVENTING_SERVICE_DEVICE_STATUS_FS

    try
    {
        cmd_line::CmdLine cmdLine(argc, argv, eventing::cmdLineArgs);
        rc = cmdLine.parse();
        rc = cmdLine.process();
    }
    catch (const std::exception& e)
    {
        logs_err("%s\n", e.what());
        eventing::showHelp();
        return rc ? rc : 1; // ensure exit is always non-zero
    }
    if (eventing::configuration.helpOptSet)
    {
        eventing::showHelp();
        return 0;
    }
    else if (eventing::configuration.diagnosticsModeOptSet)
    {
        if (eventing::configuration.dat.empty())
        {
            logs_err("Diagnostics mode requires a DAT file (-d)!\n");
            return 1;
        }
        try
        {
            return diagnostics::run(eventing::configuration.dat,
                                    eventing::configuration.event);
        }
        catch (const std::exception& e)
        {
            shortlogs_err(<< "Exception caught while running in "
                          << "diagnostics mode: '" << e.what() << "'");
            return 1;
        }
    }

    // Check standalone mode arguments
    if (eventing::configuration.standaloneMode)
    {
        try
        {
            logs_dbg(
                "Running in standalone mode with error_id=%s, device_id=%s\n",
                eventing::configuration.errorId.c_str(),
                eventing::configuration.deviceId.c_str());

            // Load just the specific event by errorId instead of the full file
            auto eventNode = event_info::EventNode::loadEventByErrorId(
                eventing::configuration.errorId, eventing::configuration.event);

            if (!eventNode)
            {
                logs_err("Error ID %s not found in event definitions!\n",
                         eventing::configuration.errorId.c_str());
                return 1;
            }

            // Check if device matches the device type pattern
            if (!eventNode->isDeviceTypeMatch(eventing::configuration.deviceId))
            {
                logs_err(
                    "Device %s doesn't match the device type pattern for error ID %s!\n",
                    eventing::configuration.deviceId.c_str(),
                    eventing::configuration.errorId.c_str());
                return 1;
            }

            // Set device ID for the event
            eventNode->device = eventing::configuration.deviceId;

            // Handle "--msg-arg2" parameter
            if (!eventing::configuration.msgArg2.empty())
            {
                if (!eventNode->getMessageArgsSize() ||
                    eventNode->getMessageArgsSize() < 2)
                {
                    logs_err(
                        "Error: Event has fewer than 2 message arguments, "
                        "but --msg-arg2 was specified. Cannot continue.\n");
                    return 1;
                }

                if (!eventNode->setMessageArg2(eventing::configuration.msgArg2))
                {
                    logs_err("Error: Failed to set custom message argument. "
                             "Cannot continue.\n");
                    return 1;
                }
            }

            // Create EventInstantiator and process the event
            try
            {
                // Let EventInstantiator handle all the pattern evaluation
                event_handler::EventInstantiator instantiator(
                    "EventInstantiator");
                eventing::RcCode result = instantiator.process(*eventNode);

                if (result != eventing::RcCode::succ)
                {
                    logs_err("Failed to instantiate event %s for device %s\n",
                             eventNode->event.c_str(),
                             eventing::configuration.deviceId.c_str());
                    return 1;
                }

                // Get the instantiated event and process with other handlers
                event_info::EventNode& instantiatedEvent =
                    instantiator.getInstantiatedEvent();
                logs_dbg("Successfully instantiated event: %s\n",
                         instantiatedEvent.errorId.c_str());

                // Run the accessor as a qualifier; suppress the event if it
                // does not pass. The external trigger (e.g. multi-gpio-monitor)
                // proved a fault GPIO transitioned, but the qualifier (e.g.
                // module power-good) decides whether the report is meaningful.
                if (!eventing::standaloneQualifierPassed(instantiatedEvent))
                {
                    logs_err(
                        "Qualifier did not pass for event [%s] device [%s]; "
                        "suppressing.\n",
                        instantiatedEvent.errorId.c_str(),
                        instantiatedEvent.device.c_str());
                    return 0;
                }

                // Create EventHandlerManager for other handlers
                event_handler::EventHandlerManager eventHdlrMgr;

#ifdef EVENTING_SERVICE_DEVICE_STATUS_FS
                event_handler::DeviceStatusHandler deviceStatus("DeviceStatus");
                eventHdlrMgr.RegisterHandler(&deviceStatus);
#endif

                message_composer::MessageComposer msgComposer("MsgComp1");
                eventHdlrMgr.RegisterHandler(&msgComposer);

                // Process the instantiated event with the remaining handlers
                eventHdlrMgr.RunAllHandlers(instantiatedEvent);
                logs_dbg("Successfully processed event in standalone mode\n");
            }
            catch (const std::exception& e)
            {
                shortlogs_err(<< "Failed to process event: " << e.what());
                return 1;
            }

            return 0;
        }
        catch (const std::exception& e)
        {
            logs_err("Exception caught while running in standalone mode: %s\n",
                     e.what());
            return 1;
        }
    }

    logs_err("Trying to load Events from file\n");

    // Initialization
    try
    {
        event_info::loadFromFile(
            eventing::profile::eventMap, eventing::profile::propertyFilterSet,
            eventing::profile::eventTriggerView,
            eventing::profile::eventAccessorView,
            eventing::profile::eventRecoveryView,
            eventing::configuration.event);
    }
    catch (const std::exception& e)
    {
        shortlogs_err(<< "Exception caught while load profiles: " << e.what());
        return 1;
    }

#ifdef EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM
    // Must complete before any thread can handle events, otherwise the
    // default OK status can overwrite health already published for a device
    try
    {
        if (tal::TelemetryAggregator::namespaceInit(tal::ProcessType::Producer,
                                                    "nvidia-monitor-eventing"))
        {
            logs_err(
                "Initialized shared memory for producer service nvidia-monitor-eventing");
        }
        auto& talInstance = event_tal::TalHealthMRD::getInstance();
        talInstance.initializeSharedMemory(eventing::profile::deviceAssociation,
                                           eventing::profile::eventMap);
    }
    catch (const std::exception& e)
    {
        shortlogs_err(<< "Exception caught while initializing shared memory: "
                      << e.what());
        return -1;
    }
#endif

    // event_info::printMap(eventing::profile::eventMap);

    // Register event handlers
    message_composer::MessageComposer msgComposer("MsgComp1");

    // Create threadpool manager
    try
    {
        event_detection::threadpoolManager =
            std::make_unique<ThreadpoolManager>(
                eventing::configuration.running_thread_limit,
                eventing::configuration.total_thread_limit);
    }
    catch (const std::exception& e)
    {
        shortlogs_err(<< "Exception caught while creating threadpool: "
                      << e.what());
        return 1;
    }

    event_detection::queue =
        std::make_unique<PcQueueType>(PROPERTIESCHANGED_QUEUE_SIZE);

    event_detection::eventTriggerView = eventing::profile::eventTriggerView;
    event_detection::eventAccessorView = eventing::profile::eventAccessorView;
    event_detection::eventRecoveryView = eventing::profile::eventRecoveryView;

#ifdef EVENTING_SERVICE_DEVICE_STATUS_FS
    event_handler::DeviceStatusHandler deviceStatus("DeviceStatus");
#endif // EVENTING_SERVICE_DEVICE_STATUS_FS
    event_handler::ClearEvent clearEvent("ClearEvent");
    event_handler::EventHandlerManager eventHdlrMgr("EventHandlerManager");

#ifndef EVENTING_FEATURE_ONLY
    event_handler::RootCauseTracer rootCauseTracer("RootCauseTracer",
                                                   eventing::profile::datMap);

    selftest::Selftest selftest("bootupSelftest", eventing::profile::datMap);
    selftest::ReportResult rep_res;
#endif // EVENTING_FEATURE_ONLY

    event_detection::EventDetection eventDetection(
        "EventDetection1", &eventing::profile::eventMap,
        &eventing::profile::propertyFilterSet, &eventHdlrMgr);

#ifndef EVENTING_FEATURE_ONLY
    auto thread = std::make_unique<std::thread>([rep_res, selftest,
                                                 eventDetection]() mutable {
        PROFILING_SWITCH(selftest::TsLatcher TS("bootup-selftest"));
        logs_wrn("started bootup selftest\n");
        ThreadpoolGuard guard(event_detection::threadpoolManager.get());
        if (!guard.was_successful())
        {
            // the threadpool has reached the max queued tasks limit,
            // don't run this event thread
            logs_err(
                "Thread pool over maxTotal tasks limit, exiting bootup selftest thread\n");
            return;
        }

        bool reEvalLogs = isHmcBootup();
        if (false == reEvalLogs)
        {
            logs_err(
                "Did not detect HMC Boot-up. Will not resolve all logs.\n");
        }
        else
        {
            logs_err(
                "HMC Boot-up detected. All logs will be resolved. Logs will be "
                "regenerated for active conditions based on Self Test.\n");
        }

        if (selftest.performEntireTree(rep_res,
                                       std::vector<std::string>{"data_dump"},
                                       reEvalLogs) != eventing::RcCode::succ)
        {
            logs_err("Bootup Selftest failed\n");
            return;
        }
        for (const auto& entry : rep_res)
        {
            logs_dbg("SelfTest Device: %s\n", entry.first.c_str());
            if (selftest.evaluateDevice(entry.second))
            {
                logs_dbg("Device %s healthy based on SelfTest.\n",
                         entry.first.c_str());
            }
            else
            {
                logs_err(
                    "SelfTest for Device %s failed. One or more event logs have been created for this device.\n",
                    entry.first.c_str());
            }
        }
        logs_err("finished bootup selftest\n");
    });

    if (thread != nullptr)
    {
        thread->detach();
    }
    else
    {
        logs_err("Create thread to process event failed!\n");
    }

    /* Event handlers registration order is important - msgComposer uses data
    acquired by previous handlers; handlers are used in registration order. */
    eventHdlrMgr.RegisterHandler(&rootCauseTracer);
#endif // EVENTING_FEATURE_ONLY
    eventHdlrMgr.RegisterHandler(&msgComposer);
#ifdef EVENTING_SERVICE_DEVICE_STATUS_FS
    eventHdlrMgr.RegisterHandler(&deviceStatus);
#endif // EVENTING_SERVICE_DEVICE_STATUS_FS
    eventHdlrMgr.RegisterHandler(&clearEvent);

    logs_dbg("Creating %s\n", (const char*)mon_evt::SERVICE_BUSNAME);
    sd_bus* mainThreadBus = nullptr;
    rc = sd_bus_default_system(&mainThreadBus);
    logs_dbg("main thread dbus connection is %p\n", mainThreadBus);
    if (rc < 0)
    {
        logs_dbg("Failed to connect to system bus\n");
    }

    try
    {
        auto io = std::make_shared<boost::asio::io_context>();

#if defined(EVENTING_SERVICE_DEVICE_STATUS_FS) &&                              \
    defined(EVENTING_SERVICE_DEVICE_STATUS_NVIDIA_SHMEM)
        // Watch before publishing the existing devices and before the event
        // threads start, so no devinfofs update is missed
        event_handler::DeviceStatusPublisher deviceStatusPublisher(*io);
        deviceStatusPublisher.start();
#endif

        startWorkerThread(io);

        auto sdbusp =
            std::make_shared<sdbusplus::asio::connection>(*io, mainThreadBus);

        sdbusp->request_name(mon_evt::SERVICE_BUSNAME);
        auto server = sdbusplus::asio::object_server(sdbusp);
        auto iface = server.add_interface(mon_evt::TOP_OBJPATH,
                                          mon_evt::SERVICE_IFCNAME);
        auto eventMatcher =
            eventDetection.startEventDetection(&eventDetection, sdbusp);

        iface->initialize();

#ifdef EVENTING_FEATURE_ONLY
        if (isHmcBootup())
        {
            logs_err("Performing Eventing Bootup initial checks.\n");
            bootUpEventsDetection(eventDetection);
        }
        else
        {
            logs_err("NOT Performing Eventing Bootup.\n");
        }
#endif // EVENTING_FEATURE_ONLY

        logs_err("NVIDIA Monitor and Eventing daemon is ready.\n");
        io->run();
    }
    catch (const std::exception& e)
    {
        logs_err("%s\n", e.what());
        return -1;
    }

    return 0;
}

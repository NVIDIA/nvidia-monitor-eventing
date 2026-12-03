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

#include "util.hpp"

#include "dbus_accessor.hpp"
#include "log.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/interprocess/exceptions.hpp>
#include <boost/interprocess/sync/file_lock.hpp>
#include <nlohmann/json.hpp>

#include <cerrno>
#include <iostream>
#include <thread>
#include <unordered_map>
#include <utility>

namespace util
{

/**
 * With GPU naming changes, 'deviceId' also changed, it is NOT a sequence [1-8]
 */
struct MatchDevice
{
    std::string name;
    int deviceId;
};

std::unordered_map<std::string, struct MatchDevice> deviceNameMap = {
    {"ERoT_GPU_SXM_1", {"ERoT_GPU0", 0}},
    {"ERoT_GPU_SXM_2", {"ERoT_GPU1", 1}},
    {"ERoT_GPU_SXM_3", {"ERoT_GPU2", 2}},
    {"ERoT_GPU_SXM_4", {"ERoT_GPU3", 3}},
    {"ERoT_GPU_SXM_5", {"ERoT_GPU4", 4}},
    {"ERoT_GPU_SXM_6", {"ERoT_GPU5", 5}},
    {"ERoT_GPU_SXM_7", {"ERoT_GPU6", 6}},
    {"ERoT_GPU_SXM_8", {"ERoT_GPU7", 7}},

    {"GPU_SXM_1", {"GPU0", 0}},
    {"GPU_SXM_2", {"GPU1", 1}},
    {"GPU_SXM_3", {"GPU2", 2}},
    {"GPU_SXM_4", {"GPU3", 3}},
    {"GPU_SXM_5", {"GPU4", 4}},
    {"GPU_SXM_6", {"GPU5", 5}},
    {"GPU_SXM_7", {"GPU6", 6}},
    {"GPU_SXM_8", {"GPU7", 7}},

    {"GPU_SXM_1_DRAM_0", {"GPUDRAM0", 0}},
    {"GPU_SXM_2_DRAM_0", {"GPUDRAM1", 1}},
    {"GPU_SXM_3_DRAM_0", {"GPUDRAM2", 2}},
    {"GPU_SXM_4_DRAM_0", {"GPUDRAM3", 3}},
    {"GPU_SXM_5_DRAM_0", {"GPUDRAM4", 4}},
    {"GPU_SXM_6_DRAM_0", {"GPUDRAM5", 5}},
    {"GPU_SXM_7_DRAM_0", {"GPUDRAM6", 6}},
    {"GPU_SXM_8_DRAM_0", {"GPUDRAM7", 7}}};

/**
 * @brief This is a regular expression for ranges
 *        Also matches empty brackets []
 */
constexpr auto RANGE_REGEX = "\\[[0-9]*-*[0-9]*\\]";

constexpr auto RANGE_REGX_STR = ".*(\\[[0-9]*\\-*[0-9]*\\]).*";
const auto RangeRepeaterIndicatorLength = ::strlen(RangeRepeaterIndicator);

/**
 *  this regex matches: "GPU2", "GPU5-ERoT", "NVSwitch2"
 */
constexpr auto DEVICE_RANGE_REGX = ".*([0-9]+)$|.*([0-9]+)\\-.*";

std::string matchedRegx(const std::string& str, const std::string& rgx)
{
    const std::regex reg{rgx};
    std::smatch match;
    std::string ret{""};
    if (std::regex_search(str, match, reg))
    {
        auto size = match.size();
        while (size--)
        {
            const std::string matched = match[size];
            if (matched.empty() == false)
            {
                ret = matched;
                break;
            }
        }
    }
    return ret;
}

bool existsRegx(const std::string& str, const std::string& rgx)
{
    auto matched = matchedRegx(str, rgx);
    return matched.empty() == false;
}

std::string removeRange(const std::string& str)
{
    std::string ret{str};
    if (str.empty() == false)
    {
        std::string matched = matchedRegx(ret, RANGE_REGX_STR);
        auto pos = std::string::npos;
        if (matched.empty() == true)
        {
            matched = matchedRegx(ret, DEVICE_RANGE_REGX);
            if (matched.empty() == false)
            {
                pos = ret.find_last_of(matched);
            }
        }
        else
        {
            pos = ret.find(matched);
        }
        if (pos != std::string::npos)
        {
            ret.erase(pos, matched.size());
        }
    }
    return ret;
}

int getMappedDeviceId(const std::string& deviceName)
{
    // check if the deviceName is present on deviceNameMap,
    // if so returns the 'deviceId' from this name mapping
    if (util::deviceNameMap.count(deviceName) != 0)
    {
        auto deviceNameInfo = util::deviceNameMap.at(deviceName);
        logs_dbg("deviceName: %s mapToName: %s deviceId: %d\n",
                 deviceName.c_str(), deviceNameInfo.name.c_str(),
                 deviceNameInfo.deviceId);
        return deviceNameInfo.deviceId;
    }
    logs_dbg("deviceName: %s deviceId = util::InvalidDeviceId = -1\n",
             deviceName.c_str());
    return util::InvalidDeviceId;
}

int getDeviceId(const std::string& deviceName, const std::string& range)
{
    std::string validRange{range};
    int ret = -1;
    if (range.empty() == true)
    {
        validRange = DEVICE_RANGE_REGX;
        ret = 0;
    }

    auto info = getMinMaxRange(validRange);
    auto minMax = std::get<std::vector<int>>(info);
    if (minMax.size() == 2)
    {
        // it should start from the highiest value,
        auto counter = minMax.at(1);
        for (; counter >= minMax.at(0); --counter)
        {
            auto rangeDigit = std::to_string(counter);
            if (deviceName.find(rangeDigit) != std::string::npos)
            {
                ret = counter;
                break;
            }
        }
    }
    return ret;
}

std::tuple<std::vector<int>, std::string> getMinMaxRange(const std::string& rgx)
{
    std::vector<int> minMax;
    std::string matchedRegex{""};

    matchedRegex =
        (rgx.find_first_of("[") == 0 && rgx.find_last_of("]") == rgx.size() - 1)
            ? rgx
            : matchedRegx(rgx, RANGE_REGX_STR);
    if (matchedRegex.empty() == false)
    {
        auto regxStr = matchedRegex;
        // remote brackets
        regxStr.erase(regxStr.size() - 1, 1);
        regxStr.erase(0, 1);
        std::vector<std::string> values;
        boost::split(values, regxStr, [](char c) { return c == '-'; });
        if (values.size() == 2)
        {
            minMax.push_back(std::stoi(values[0]));
            minMax.push_back(std::stoi(values[1]));
        }
    }
    return std::make_tuple(minMax, matchedRegex);
}

std::string getDeviceName(const std::string& name)
{
    std::string deviceName{""};
    if (name.empty() == false && existsRange(name) == false)
    {
        auto lastSlash = name.find_last_of("/");
        if (lastSlash != std::string::npos)
        {
            deviceName = name.substr(lastSlash + 1);
        }
        else
        {
            deviceName = name;
        }
    }
    return deviceName;
}

void printThreadId(const char* funcName)
{
    std::thread::id this_id = std::this_thread::get_id();
    std::cout << funcName << " thread id: " << this_id << std::endl;
}

RangeInformation getRangeInformation(const std::string& str)
{
    SizeString sizeString{0};
    StringPosition stringPosition{std::string::npos};
    std::string fullRegxString{""};
    std::vector<int> minMax;
    std::string matchedRegex = matchedRegx(str, RANGE_REGX_STR);

    // std::regex_search does not work for str="blabla []" nor for str="[0-9]"
    if (matchedRegex.empty() == true)
    {
        auto openBracketsPos = str.find_first_of("[");
        if (openBracketsPos != std::string::npos)
        {
            auto closeBrackets = str.find_last_of("]");
            if (closeBrackets != std::string::npos)
            {
                // first case regex is the string itself, i.e, str = [0-9]
                if (openBracketsPos == 0 && closeBrackets == (str.size() - 1))
                {
                    matchedRegex = str;
                }
                else // check for empty brackets
                {
                    std::string auxRange{"["};
                    while (++openBracketsPos <= closeBrackets)
                    {
                        if (str.at(openBracketsPos) == ']')
                        {
                            auxRange.push_back(str.at(openBracketsPos));
                            // empty brackets, size = 2
                            matchedRegex = auxRange;
                            break;
                        }
                        else if (isspace(str.at(openBracketsPos)) == 0)
                        {
                            break; // not empty brackets
                        }
                    }
                }
            }
        }
    }

    if (matchedRegex.empty() == false)
    {
        auto auxPosition = str.find(matchedRegex);
        if (auxPosition != std::string::npos)
        {
            // Walk left without underflowing size_t. Stop at index 0 or
            // at a space character; the prior form used post-decrement
            // in the loop condition which decremented auxPosition past
            // zero and only avoided UB by relying on the immediate
            // ++auxPosition fix-up below.
            while (auxPosition > 0 && str.at(auxPosition - 1) != ' ')
            {
                --auxPosition;
            }
            stringPosition = auxPosition;
            while (auxPosition < str.size() && str.at(auxPosition) != ' ')
            {
                sizeString++;
                auxPosition++;
            }
            fullRegxString = str.substr(stringPosition, sizeString);
        }
    }
    return std::make_tuple(sizeString, stringPosition, fullRegxString);
}

std::string revertRangeRepeated(const std::string& str, size_t pos)
{
    std::string strRegex{str};
    auto position = pos;
    if (pos == std::string::npos)
    {
        position = str.find_first_of(RangeRepeaterIndicator);
    }

    // TODO create a vector of Regular expressions for cases more than one
    std::string matchedRegex = matchedRegx(strRegex, RANGE_REGX_STR);
    while (position != std::string::npos)
    {
        // TODO use matchedRegex[indexed]
        if (matchedRegex.empty() == false)
        {
            auto nextRegRegxPosition = strRegex.find_first_of("[", position);
            while (position != std::string::npos &&
                   (nextRegRegxPosition == std::string::npos ||
                    position < nextRegRegxPosition))
            {
                strRegex.replace(position, RangeRepeaterIndicatorLength,
                                 matchedRegex);
                position = strRegex.find_first_of(
                    RangeRepeaterIndicator, position + matchedRegex.size());
            }
        }
    }
    return strRegex;
}

std::string makeRangeForRegexSearch(const std::string& rangeStr)
{
    auto rangePosition = rangeStr.find_first_of("[");
    if (rangePosition == std::string::npos)
    {
        return rangeStr;
    }
    const std::string match{"[0-9]+"};
    std::string matchRegx{rangeStr};
    while (rangePosition != std::string::npos)
    {
        auto size = matchRegx.find_first_of("]", rangePosition) -
                    rangePosition + 1;
        matchRegx.replace(rangePosition, size, match);
        rangePosition = matchRegx.find_first_of("[", rangePosition + size - 1);
    }
    auto rangeRepeaterPosition =
        matchRegx.find_first_of(RangeRepeaterIndicator);
    while (rangeRepeaterPosition != std::string::npos)
    {
        matchRegx.replace(rangeRepeaterPosition, RangeRepeaterIndicatorLength,
                          match);
        rangeRepeaterPosition = matchRegx.find_first_of(RangeRepeaterIndicator,
                                                        rangeRepeaterPosition);
    }
    return matchRegx;
}

void splitDeviceTypeForRegxSearch(const std::string& deviceType,
                                  std::vector<std::string>& devTypePieces)
{
    decltype(deviceType.size()) start = 0;
    decltype(start) counter = 0;
    std::regex regxUnderscore{"_[A-Za-z]+"};
    std::sregex_token_iterator noMatches;
    std::sregex_token_iterator piece(deviceType.begin(), deviceType.end(),
                                     regxUnderscore, -1);
    /**  split the device type by undescore applying some criteria
               does not  split if next character is a digit nor '['
            GPU_SXM_[1-8]_DRAM_0 => "GPU", "SMX_[1-8]+", "DRAM_0"
    */
    for (; piece != noMatches; piece++)
    {
        std::string subStr = *piece;
        if (subStr.empty() == false)
        {
            std::string prevPart{""};
            counter = deviceType.find(subStr, start);
            // it is also necessary to consider parts that do not match
            if (start > 0 && counter > 0)
            {
                prevPart = deviceType.substr(start + 1, counter - start - 1);
                start = counter;
            }
            start += subStr.size();
            devTypePieces.push_back(makeRangeForRegexSearch(prevPart + subStr));
        }
    }
    if (devTypePieces.empty() == true)
    {
        devTypePieces.push_back(makeRangeForRegexSearch(deviceType));
    }
}

bool matchRegexString(const std::string& regstr, const std::string& str)
{
#if 1 // using  device_id language, keept old code for reference
    if (regstr == str)
    {
        return true;
    }
    device_id::DeviceIdPattern pattern(regstr);
    return pattern.matches(str);
#else
    std::string myRegStr{regstr};
    std::string myStr{str};
    auto valRangRepeatPos = regstr.find_first_of(util::RangeRepeaterIndicator);
    if (valRangRepeatPos != std::string::npos)
    {
        myRegStr = revertRangeRepeated(regstr, valRangRepeatPos);
    }
    myRegStr = makeRangeForRegexSearch(myRegStr);
    const std::regex r{myRegStr};
    return std::regex_match(myStr, r);
#endif
}

std::regex createRegexDigitsRange(const std::string& pattern)
{
    std::string regxStr{"("};
    bool last_digit = false;
    for (auto it = pattern.cbegin(); it != pattern.cend(); ++it)
    {
        if (std::isdigit(*it) == true)
        {
            if (last_digit == false)
            {
                last_digit = true;
                regxStr += RANGE_REGEX;
            }
        }
        else
        {
            regxStr.push_back(*it);
            last_digit = false;
        }
    }
    regxStr += ")";
    std::regex reg;
    reg.assign(regxStr);
    return reg;
}

/**
 * The 'const DeviceIdData* devIdData' if present comes from the event
 *    @sa EventNode::getDataDeviceType()
 *    @sa util::DeviceIdData
 *
 * Tests that cover this method:
 * grep TEST\(IntroduceDeviceInObjectpath util_test.cpp
    TEST(IntroduceDeviceInObjectpath, DoubleRangeDoubleRangeViewWithDeviceData)
    TEST(IntroduceDeviceInObjectpath, SingleRangeWithDeviceData)
    TEST(IntroduceDeviceInObjectpath, DoubleDeviceWithDeviceData)
    TEST(IntroduceDeviceInObjectpath, NoRangeWithDeviceIdData)
 */
std::string introduceDeviceInObjectpath(
    const std::string& objPath, const device_id::PatternIndex& deviceIndex)
{
    std::string ret{objPath};
    device_id::DeviceIdPattern objPattern(objPath);
    std::stringstream ss;
    ss << deviceIndex;
    // objPath should have a range specification, if not just return itself
    if (objPattern.dim() > 0)
    {
        if (deviceIndex.dim() == objPattern.dim())
        {
            ret = objPattern.eval(deviceIndex);
        }
        else
        {
            logs_err("indexes do NOT match ret='%s' index=%s objPath='%s'\n",
                     ret.c_str(), ss.str().c_str(), objPath.c_str());
            return ret;
        }
    }
    // else return objPath, ret is already set
    logs_dbg("ret='%s' index=%s objPath='%s'\n", ret.c_str(), ss.str().c_str(),
             objPath.c_str());
    return ret;
}

std::string getDeviceHealth(const std::string& device)
{
    try
    {
        const std::string healthInterface(
            "xyz.openbmc_project.State.Decorator.Health");
        dbus::DirectObjectMapper om;
        std::vector<std::string> objPaths =
            om.getAllDevIdObjPaths(device, healthInterface);
        if (!objPaths.empty())
        {
            for (const auto& objPath : objPaths)
            {
                auto propVariant =
                    dbus::readDbusProperty(objPath, healthInterface, "Health");

                // assuming health is the same for all, exit early on first if
                // succeed
                if (isValidVariant(propVariant))
                {
                    std::string dbusHealth =
                        data_accessor::PropertyValue(propVariant).getString();
                    if (dbusHealth ==
                        "xyz.openbmc_project.State.Decorator.Health.HealthType.Critical")
                    {
                        return "Critical";
                    }
                    else if (
                        dbusHealth ==
                        "xyz.openbmc_project.State.Decorator.Health.HealthType.Warning")
                    {
                        return "Warning";
                    }
                    else if (
                        dbusHealth ==
                        "xyz.openbmc_project.State.Decorator.Health.HealthType.OK")
                    {
                        return "OK";
                    }
                    else
                    {
                        logs_err("Object %s returned unknown health value\n",
                                 objPath.c_str());
                    }
                }
                else
                {
                    logs_err("Unable to read health from object %s\n",
                             objPath.c_str());
                }
            }
        }
        else // ! objPaths.empty()
        {
            logs_err("No object paths found in the subtree of "
                     "'xyz.openbmc_project.ObjectMapper' "
                     "corresponding to the '%s' device id "
                     "and implementing the '%s' interface\n",
                     device.c_str(), healthInterface.c_str());
        }
    }
    catch (const sdbusplus::exception::SdBusError& e)
    {
        std::cerr << "ERROR WITH SDBUSPLUS BUS " << e.what() << "\n";
        logs_err("Failed to establish sdbusplus connection %s\n", e.what());
    }

    logs_err("getDeviceHealth for device %s failed\n", device.c_str());
    return "";
}

namespace file_util
{

/**
 * @brief Write file content with timed lock protection
 * @return 0 - succ; otherwise - fail
 */
int writeJson2File(const std::string& filePath, const nlohmann::json& j)
{
    try
    {
        // Create file if not exist
        std::ofstream outfile(filePath, std::ios_base::app);
        outfile.close();

        boost::interprocess::file_lock fileLock(filePath.c_str());
        auto start = std::chrono::steady_clock::now();
        auto timeout = boost::posix_time::milliseconds(FLOCK_TIMEOUT);

        while (!fileLock.timed_lock(
            boost::posix_time::microsec_clock::universal_time() + timeout))
        {
            auto now = std::chrono::steady_clock::now();
            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - start)
                    .count();

            if (elapsed >= FLOCK_TIMEOUT)
            {
                logs_err("Get flock of %s timeout!\n", filePath.c_str());
                return -1;
            }
        }

        std::ofstream ofs(filePath);

        if (!ofs.is_open())
        {
            logs_err("Can't open file %s!\n", filePath.c_str());
            return -2;
        }

        ofs << j.dump(2);
        ofs.close();

        fileLock.unlock();
    }
    catch (const std::exception& ex)
    {
        logs_err("A std::exception error occurred: %s on %s\n", ex.what(),
                 filePath.c_str());
        return -3;
    }
    catch (const boost::exception& ex)
    {
        logs_err("A boost::exception error occurred: %s\n",
                 boost::diagnostic_information(ex).c_str());
        return -4;
    }
    catch (...)
    {
        logs_err("Caught an unknown error\n");
        return -5;
    }
    return 0;
}

namespace
{

/**
 * @brief Lock the whole file with an open file description lock, which
 * excludes other threads of this process as well, is not released by closing
 * other descriptors of the file, and conflicts with the record locks of
 * writeJson2File.
 * @return true - locked; false - timeout or error
 */
bool lockFile(int fd, short type, const std::string& filePath)
{
    struct flock fl = {};
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    auto start = std::chrono::steady_clock::now();
    while (fcntl(fd, F_OFD_SETLK, &fl) != 0)
    {
        if (errno != EAGAIN && errno != EACCES)
        {
            logs_err("Lock %s failed, errno = %d!\n", filePath.c_str(), errno);
            return false;
        }
        if (std::chrono::steady_clock::now() - start >=
            std::chrono::milliseconds(FLOCK_TIMEOUT))
        {
            logs_err("Get flock of %s timeout!\n", filePath.c_str());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

bool readFd(int fd, std::string& content)
{
    struct stat st = {};
    if (fstat(fd, &st) != 0)
    {
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0)
    {
        errno = EINVAL;
        return false;
    }
    if (st.st_size > maxJsonFileSize)
    {
        errno = EFBIG;
        return false;
    }
    content.resize(static_cast<std::size_t>(st.st_size));
    std::size_t total = 0;
    while (total < content.size())
    {
        ssize_t n = pread(fd, content.data() + total, content.size() - total,
                          static_cast<off_t>(total));
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            errno = EIO;
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    return true;
}

bool writeFd(int fd, const std::string& content)
{
    while (ftruncate(fd, 0) != 0)
    {
        if (errno != EINTR)
        {
            return false;
        }
    }
    std::size_t total = 0;
    while (total < content.size())
    {
        ssize_t n = pwrite(fd, content.data() + total, content.size() - total,
                           static_cast<off_t>(total));
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            errno = EIO;
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    return true;
}

/**
 * @brief Unlock and close the descriptor on every return path. Closing alone
 * releases the lock only after the close notification, a publisher reading
 * the file on that notification would find the lock still held.
 */
struct FdGuard
{
    int fd;
    bool locked = false;
    ~FdGuard()
    {
        if (fd >= 0)
        {
            if (locked)
            {
                struct flock fl = {};
                fl.l_type = F_UNLCK;
                fl.l_whence = SEEK_SET;
                fcntl(fd, F_OFD_SETLK, &fl);
            }
            close(fd);
        }
    }
};

} // namespace

bool readJsonFile(const std::string& filePath, nlohmann::json& j)
{
    // Non-blocking open so a FIFO can't stall the caller
    FdGuard guard{
        open(filePath.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
    struct stat st = {};
    if (guard.fd < 0 || fstat(guard.fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        return false;
    }
    struct flock fl = {};
    fl.l_type = F_RDLCK;
    fl.l_whence = SEEK_SET;
    if (fcntl(guard.fd, F_OFD_SETLK, &fl) != 0)
    {
        return false;
    }
    guard.locked = true;
    std::string content;
    if (!readFd(guard.fd, content))
    {
        return false;
    }
    j = nlohmann::json::parse(content, nullptr, false);
    return !j.is_discarded();
}

int updateJsonFile(const std::string& filePath,
                   const std::function<bool(nlohmann::json&)>& update)
{
    FdGuard guard{open(filePath.c_str(),
                       O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644)};
    if (guard.fd < 0)
    {
        logs_err("Can't open file %s, errno = %d!\n", filePath.c_str(), errno);
        return -2;
    }
    if (!lockFile(guard.fd, F_WRLCK, filePath))
    {
        return -1;
    }
    guard.locked = true;

    std::string content;
    struct stat st = {};
    if (fstat(guard.fd, &st) != 0)
    {
        logs_err("Stat file %s failed, errno = %d!\n", filePath.c_str(), errno);
        return -3;
    }
    // An oversized file is invalid content, overwrite it instead of blocking
    // every later update
    if (st.st_size <= maxJsonFileSize && !readFd(guard.fd, content))
    {
        logs_err("Read file %s failed, errno = %d!\n", filePath.c_str(), errno);
        return -3;
    }
    auto j = nlohmann::json::parse(content, nullptr, false);
    if (j.is_discarded())
    {
        j = nullptr;
    }
    if (!update(j))
    {
        return 0;
    }
    if (!writeFd(guard.fd, j.dump(2, ' ', false,
                                  nlohmann::json::error_handler_t::replace)))
    {
        logs_err("Write file %s failed, errno = %d!\n", filePath.c_str(),
                 errno);
        // Keep the last valid content, restoring it needs no more space than
        // the truncate freed
        if (!writeFd(guard.fd, content))
        {
            logs_err("Restore file %s failed, errno = %d!\n", filePath.c_str(),
                     errno);
        }
        return -4;
    }
    return 0;
}
} // namespace file_util

} // namespace util

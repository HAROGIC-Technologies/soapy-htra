/* SoapySDR module for Harogic Devices
 *
 * Copyright (C) 2025 SÃ©bastien Dudek / penthertz.com
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 * Or see <https://www.gnu.org/licenses/>.
 */

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include "HarogicDevice.hpp"
#include <cctype>
#include <cstdio>
#include <initializer_list>
#include <cmath>

namespace {

constexpr uint64_t HTRA_TIMER_FREQUENCY_HZ = 125000000ULL;

constexpr uint64_t HTRA_TIMER_TICK_NS =
    1000000000ULL / HTRA_TIMER_FREQUENCY_HZ;

constexpr uint16_t HTRA_ETH_REMOTE_PORT = 5000;
constexpr int32_t HTRA_ETH_READ_TIMEOUT_MS = 5000;
constexpr const char* HAROGIC_DRIVER_REVISION = "custom-source-usb-eth-1.0";

bool deviceOpenSucceeded(const int status)
{
    // Preserve the original driver's handling of -49 as a usable open result.
    return status == 0 || status == -49;
}

std::string lowerCopy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string getFirstArg(const SoapySDR::Kwargs& args,
                        std::initializer_list<const char*> keys)
{
    for (const char* key : keys) {
        const auto it = args.find(key);
        if (it != args.end() && !it->second.empty()) return it->second;
    }
    return {};
}

std::string normalizeInterface(const std::string& value)
{
    const std::string normalized = lowerCopy(value);
    if (normalized.empty() || normalized == "usb") return "USB";
    if (normalized == "eth" || normalized == "ethernet") return "ETH";
    throw std::invalid_argument("interface must be USB or ETH");
}

int parseDeviceNumber(const std::string& value, const int fallback = 0)
{
    if (value.empty()) return fallback;
    size_t pos = 0;
    const int number = std::stoi(value, &pos, 10);
    if (pos != value.size() || number < 0 || number > 255) {
        throw std::invalid_argument("device number must be in range 0..255");
    }
    return number;
}

bool ipv4ToBytes(const std::string& ip, uint8_t out[4])
{
    in_addr address{};
    if (::inet_pton(AF_INET, ip.c_str(), &address) != 1) return false;
    std::memcpy(out, &address, 4);
    return true;
}

std::string ipv4ToString(const uint8_t ip[4])
{
    char buffer[INET_ADDRSTRLEN] = {};
    in_addr address{};
    std::memcpy(&address, ip, 4);
    const char* result = ::inet_ntop(AF_INET, &address, buffer, sizeof(buffer));
    return result ? std::string(result) : std::string();
}

std::string uidToString(const uint64_t uid)
{
    char serial[64] = {};
    std::snprintf(serial, sizeof(serial), "%" PRIX64, uid);
    return serial;
}

BootProfile_TypeDef makeBootProfile(const std::string& physicalInterface,
                                    const std::string& ipAddress,
                                    const bool streaming)
{
    BootProfile_TypeDef profile = {};

    if (physicalInterface == "ETH") {
        profile.PhysicalInterface = PhysicalInterface_TypeDef::ETH;
        profile.DevicePowerSupply = DevicePowerSupply_TypeDef::Others;
        profile.ETH_IPVersion = IPVersion_TypeDef::IPv4;
        if (!ipv4ToBytes(ipAddress, profile.ETH_IPAddress)) {
            throw std::invalid_argument("invalid IPv4 address: " + ipAddress);
        }
        profile.ETH_RemotePort = HTRA_ETH_REMOTE_PORT;
        profile.ETH_ReadTimeOut = HTRA_ETH_READ_TIMEOUT_MS;
    } else {
        profile.PhysicalInterface = PhysicalInterface_TypeDef::USB;
        // Keep the original USB behavior unchanged: discovery/capability queries
        // use USBPortOnly, while the active IQ stream uses USBPortAndPowerPort.
        profile.DevicePowerSupply = streaming
            ? DevicePowerSupply_TypeDef::USBPortAndPowerPort
            : DevicePowerSupply_TypeDef::USBPortOnly;
    }

    return profile;
}

} // namespace

SoapyHarogic::SoapyHarogic(const SoapySDR::Kwargs &args) :
    _dev_index(-1),
    _physical_interface("USB"),
    _device_number(0),
    _ip_address("192.168.1.100"),
    _dev_handle(nullptr),
    _profile{},
    _mtu(0),
    _rx_thread_running(false),
    _ring_buffer(RING_BUFFER_SIZE),
    _overflow_flag(false),
    _sample_rate(0.0),
    _center_freq(100e6),
    _ref_level(-10),
    _gain_strategy(LowNoisePreferred),
    _preamp_mode(AutoOn),
    _if_agc(false),
    _lo_mode(LOOpt_Auto),
    _native_format_selection("AUTO")
{
    // Compare compile-time SDK and runtime API versions.
    const unsigned int sdkVersion = (API_Version);
    const unsigned int runtimeVersion = Get_APIVersion();

    const auto versionString = [](unsigned int version) {
        return std::to_string((version >> 16) & 0xFF) + "." +
               std::to_string((version >> 8) & 0xFF) + "." +
               std::to_string(version & 0xFF);
    };

    SoapySDR_logf(
        SOAPY_SDR_INFO,
        "Harogic SDK header version: %s",
        versionString(sdkVersion).c_str());

    SoapySDR_logf(
        SOAPY_SDR_INFO,
        "Harogic runtime API version: %s",
        versionString(runtimeVersion).c_str());

    if (sdkVersion != runtimeVersion) {
        SoapySDR_log(
            SOAPY_SDR_WARNING,
            "Harogic SDK and runtime API versions differ. "
            "Binary compatibility is not guaranteed.");
    }
    if (args.count("serial")) _serial = args.at("serial");

    const std::string interfaceArg = getFirstArg(args, {"interface", "physical_interface"});
    const std::string deviceArg = getFirstArg(args, {"device", "device_number", "device_num", "index"});
    const std::string ipArg = getFirstArg(args, {"ip", "ip_address", "address"});

    if (!interfaceArg.empty()) {
        _physical_interface = normalizeInterface(interfaceArg);
    } else if (!ipArg.empty()) {
        _physical_interface = "ETH";
    } else {
        _physical_interface = "USB"; // Backward-compatible default.
    }

    _device_number = parseDeviceNumber(deviceArg, 0);
    if (!ipArg.empty()) _ip_address = ipArg;

    void* dev_tmp = nullptr;
    BootInfo_TypeDef binfo{};

    if (_physical_interface == "USB") {
        BootProfile_TypeDef profile = makeBootProfile("USB", _ip_address, false);

        if (!deviceArg.empty()) {
            const int status = Device_Open(&dev_tmp, _device_number, &profile, &binfo);
            if (!deviceOpenSucceeded(status)) {
                throw std::runtime_error("Harogic USB device " +
                                         std::to_string(_device_number) +
                                         " could not be opened, status=" +
                                         std::to_string(status));
            }

            _dev_index = _device_number;
            _dev_info = binfo.DeviceInfo;
            const std::string serial = uidToString(binfo.DeviceInfo.DeviceUID);
            if (_serial.empty()) _serial = serial;
            Device_Close(&dev_tmp);

            if (!_serial.empty() && _serial != serial) {
                throw std::runtime_error("USB device number " +
                                         std::to_string(_device_number) +
                                         " does not match requested serial " + _serial);
            }
        } else {
            // Preserve the original behavior: scan USB device numbers and select
            // either the requested serial or the first available receiver.
            for (int i = 0; i < 128; i++) {
                binfo = {};
                const int status = Device_Open(&dev_tmp, i, &profile, &binfo);
                if (!deviceOpenSucceeded(status)) break;

                const std::string serial = uidToString(binfo.DeviceInfo.DeviceUID);
                if (_serial.empty()) _serial = serial;
                if (_serial == serial) {
                    _dev_index = i;
                    _device_number = i;
                    _dev_info = binfo.DeviceInfo;
                    Device_Close(&dev_tmp);
                    dev_tmp = nullptr;
                    break;
                }

                Device_Close(&dev_tmp);
                dev_tmp = nullptr;
            }
        }

        if (_dev_index == -1) {
            throw std::runtime_error("Harogic USB device not found for serial: " + _serial);
        }
    } else {
        // If ETH is explicitly selected with only a serial number, try to resolve
        // the IP address from the HTRA network discovery API first.
        if (ipArg.empty() && !_serial.empty()) {
            uint8_t count = 0;
            NetworkDeviceInfo_TypeDef networkInfo[64] = {};
            uint8_t localIP[4] = {};
            uint8_t localMask[4] = {};
            if (Device_GetNetworkDeviceList(&count, networkInfo, localIP, localMask) == 0) {
                for (uint8_t i = 0; i < count; ++i) {
                    if (uidToString(networkInfo[i].DeviceUID) == _serial) {
                        _ip_address = ipv4ToString(networkInfo[i].IPAddress);
                        break;
                    }
                }
            }
        }

        BootProfile_TypeDef profile = makeBootProfile("ETH", _ip_address, false);
        const int status = Device_Open(&dev_tmp, _device_number, &profile, &binfo);
        if (!deviceOpenSucceeded(status)) {
            throw std::runtime_error("Harogic ETH device at " + _ip_address +
                                     " could not be opened, status=" +
                                     std::to_string(status));
        }

        _dev_index = _device_number;
        _dev_info = binfo.DeviceInfo;
        const std::string serial = uidToString(binfo.DeviceInfo.DeviceUID);
        if (_serial.empty()) _serial = serial;
        Device_Close(&dev_tmp);
        dev_tmp = nullptr;

        if (!_serial.empty() && _serial != serial) {
            throw std::runtime_error("ETH device at " + _ip_address +
                                     " does not match requested serial " + _serial);
        }
    }

    const std::string deviceLocation = (_physical_interface == "USB")
        ? std::string("device=") + std::to_string(_device_number)
        : std::string("ip=") + _ip_address;
    SoapySDR_logf(SOAPY_SDR_INFO,
                  "Found Harogic device: %s via %s, %s",
                  _serial.c_str(),
                  _physical_interface.c_str(),
                  deviceLocation.c_str());

    // Query capabilities without holding the device open.
    BootProfile_TypeDef profile = makeBootProfile(_physical_interface, _ip_address, false);
    int status = Device_Open(&dev_tmp, _dev_index, &profile, &binfo);
    if (!deviceOpenSucceeded(status)) {
        throw std::runtime_error("Failed to open device to query capabilities, status=" +
                                 std::to_string(status));
    }

    IQS_Profile_TypeDef default_profile;
    IQS_ProfileDeInit(&dev_tmp, &default_profile);
    for (int i = 0; i < 8; i++) {
        _available_sample_rates.push_back(default_profile.NativeIQSampleRate_SPS / (double)(1 << i));
    }
    _sample_rate = _available_sample_rates[0];
    _rx_ports["External"] = ExternalPort;
    _rx_ports["Internal"] = InternalPort;
    _rx_ports["ANT"] = ANT_Port;
    _rx_ports["T/R"] = TR_Port;
    _rx_ports["SWR"] = SWR_Port;
    _rx_ports["INT"] = INT_Port;
    _antenna = "External";
    Device_Close(&dev_tmp);
}

DataFormat_TypeDef SoapyHarogic::_select_hardware_format() const
{
    if (_native_format_selection == "CS8")
        return Complex8bit;

    if (_native_format_selection == "CS16")
        return Complex16bit;

    if (_native_format_selection == "CS32")
        return Complex32bit;

    if (_native_format_selection == "AUTO")
        return (_sample_rate > RESOLTRIG)
            ? Complex8bit
            : Complex16bit;

    throw std::runtime_error(
        "Unsupported hardware IQ format: " +
        _native_format_selection);
}

SoapyHarogic::~SoapyHarogic() {
    deactivateStream(nullptr, 0, 0);
}

std::string SoapyHarogic::getDriverKey() const { return "Harogic"; }
std::string SoapyHarogic::getHardwareKey() const { return "HTRA"; }
SoapySDR::Kwargs SoapyHarogic::getHardwareInfo() const {
    SoapySDR::Kwargs info;
    info["serial"] = _serial;
    info["model"] = std::to_string(_dev_info.Model);
    info["hardware_version"] = std::to_string(_dev_info.HardwareVersion);
    info["driver_revision"] = HAROGIC_DRIVER_REVISION;
    info["interface"] = _physical_interface;
    if (_physical_interface == "USB") info["device"] = std::to_string(_device_number);
    else info["ip"] = _ip_address;
    return info;
}
size_t SoapyHarogic::getNumChannels(const int dir) const { return (dir == SOAPY_SDR_RX) ? 1 : 0; }

std::vector<std::string> SoapyHarogic::getStreamFormats(
    const int, const size_t) const
{
    return {SOAPY_SDR_CF32};
}

std::string SoapyHarogic::getNativeStreamFormat(
    const int, const size_t, double &fullScale) const
{
    fullScale = 1.0;
    return SOAPY_SDR_CF32;
}

SoapySDR::ArgInfoList SoapyHarogic::getStreamArgsInfo(const int, const size_t) const {
    SoapySDR::ArgInfoList infos;
    SoapySDR::ArgInfo format_arg;
    format_arg.key = "native_format";
    format_arg.name = "Hardware IQ Format";
    format_arg.description =
        "Select the hardware IQ format. "
        "AUTO selects based on sample rate. "
        "SoapySDR output is always CF32.";
    format_arg.type = SoapySDR::ArgInfo::STRING;
    // Add CS32 to the dropdown options
    format_arg.options = {"AUTO", "CS32", "CS16", "CS8"};
    format_arg.value = "AUTO";
    infos.push_back(format_arg);
    return infos;
}

SoapySDR::Stream *SoapyHarogic::setupStream(
    const int direction,
    const std::string &format,
    const std::vector<size_t> &,
    const SoapySDR::Kwargs &args)
{
    std::lock_guard<std::mutex> lifecycleLock(_lifecycle_mutex);
    std::lock_guard<std::mutex> lock(_device_mutex);

if (_rx_thread_running)
    throw std::runtime_error(
        "Cannot set up stream while streaming");

    if (direction != SOAPY_SDR_RX)
        throw std::runtime_error(
            "Harogic driver only supports RX");

    if (format != SOAPY_SDR_CF32)
        throw std::runtime_error(
            "Harogic driver only supports CF32 output");

    _native_format_selection =
        args.count("native_format")
        ? args.at("native_format")
        : "AUTO";

    if (_native_format_selection != "AUTO" &&
        _native_format_selection != "CS8" &&
        _native_format_selection != "CS16" &&
        _native_format_selection != "CS32") {
        throw std::runtime_error(
            "Unsupported hardware IQ format: " +
            _native_format_selection);
    }

    SoapySDR_logf(
        SOAPY_SDR_INFO,
        "Native format selection: %s",
        _native_format_selection.c_str());

    return (SoapySDR::Stream *)this;
}

void SoapyHarogic::closeStream(SoapySDR::Stream *stream)
{
    std::lock_guard<std::mutex> lifecycleLock(_lifecycle_mutex);

    _deactivate_stream();

    std::lock_guard<std::mutex> deviceLock(_device_mutex);
    std::lock_guard<std::mutex> bufferLock(_buffer_mutex);

    _discardedSamples += _ring_buffer.size();
    _ring_buffer.clear();

    _bufferTimestamp = 0;
    _bufferTicksPerSample = 0;
    _bufferTimestampValid = false;

    _overflow_flag = false;

    _native_format_selection = "AUTO";
}

size_t SoapyHarogic::getStreamMTU(SoapySDR::Stream *) const
{
    // Software MTU independent of hardware packet size.
    return 8192;
}


int SoapyHarogic::activateStream(SoapySDR::Stream *, const int, const long long, const size_t) {
    std::lock_guard<std::mutex> lifecycleLock(_lifecycle_mutex);

    if (_rx_thread_running)
        return 0;

    // Clean up any previous worker and device handle.
    _deactivate_stream();

    std::lock_guard<std::mutex> lock(_device_mutex);

    try {
        BootProfile_TypeDef bprofile = makeBootProfile(_physical_interface, _ip_address, true);
        BootInfo_TypeDef binfo{};
        int ret = Device_Open(&_dev_handle, _dev_index, &bprofile, &binfo);
        if (!deviceOpenSucceeded(ret)) {
            throw std::runtime_error("Device_Open failed with code " + std::to_string(ret));
        }

        if (_physical_interface == "USB") {
            SoapySDR_logf(SOAPY_SDR_INFO, "Opening stream via USB, device=%d", _device_number);
        } else {
            SoapySDR_logf(SOAPY_SDR_INFO, "Opening stream via ETH, ip=%s, port=%u",
                          _ip_address.c_str(), static_cast<unsigned>(HTRA_ETH_REMOTE_PORT));
        }

        IQS_ProfileDeInit(&_dev_handle, &_profile);
        _profile.Atten = -1;
        _profile.BusTimeout_ms = 1000;
        _profile.TriggerSource = Bus;
        _profile.TriggerMode = Adaptive;

        // Handle format selection, including the unsupported CF32 case
        _profile.DataFormat = _select_hardware_format();

        _profile.CenterFreq_Hz = _center_freq;
        _profile.RefLevel_dBm = _ref_level;
        _profile.DecimateFactor = (uint32_t)(_available_sample_rates[0] / _sample_rate);
        _profile.RxPort = _rx_ports.at(_antenna);
        _profile.GainStrategy = _gain_strategy;
        _profile.Preamplifier = _preamp_mode;
        _profile.EnableIFAGC = _if_agc;
        _profile.LOOptimization = _lo_mode;

        std::string formatStr;

        switch (_profile.DataFormat) {
            case Complex32bit:
                formatStr = "CS32 (Native)";
                break;
            case Complex16bit:
                formatStr = "CS16 (Native)";
                break;
            case Complex8bit:
                formatStr = "CS8 (Native)";
                break;
            default:
                formatStr = "Unknown";
                break;
        }


        SoapySDR_log(SOAPY_SDR_INFO, "[ SoapyHarogic by FlUxIuS @ Penthertz.com ]");
        SoapySDR_log(SOAPY_SDR_INFO, "--- Harogic Activating Stream with Settings ---");
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Center Frequency: %.3f MHz", _profile.CenterFreq_Hz / 1e6);
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Sample Rate:      %.3f MS/s", _sample_rate / 1e6);
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Sample Format:    %s", formatStr.c_str());
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Reference Level:  %d dBm", (int)_profile.RefLevel_dBm);
        std::string antennaName = "Unknown";
        for (const auto& pair : _rx_ports) { if (pair.second == _profile.RxPort) { antennaName = pair.first; break; } }
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Antenna:          %s", antennaName.c_str());
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Preamp:           %s", (_profile.Preamplifier == AutoOn) ? "Auto" : "Off");
        SoapySDR_logf(SOAPY_SDR_INFO, "  - IF AGC:           %s", _profile.EnableIFAGC ? "On" : "Off");
        std::string gainStratStr = (_profile.GainStrategy == LowNoisePreferred) ? "Low Noise" : "High Linearity";
        SoapySDR_logf(SOAPY_SDR_INFO, "  - Gain Strategy:    %s", gainStratStr.c_str());
        SoapySDR_log(SOAPY_SDR_INFO, "---------------------------------------------");

        IQS_Profile_TypeDef actualProfile{};
        IQS_StreamInfo_TypeDef info{};

        ret = IQS_Configuration(
            &_dev_handle,
            &_profile,
            &actualProfile,
            &info);

        if (ret != 0)
            throw std::runtime_error(
                "IQS_Configuration failed with code " +
                std::to_string(ret));

        _profile = actualProfile;
        
        _mtu = info.PacketSamples;
        if (_mtu == 0) throw std::runtime_error("Device returned an MTU of 0 samples.");
        
        ret = IQS_BusTriggerStart(&_dev_handle);
        if (ret != 0) throw std::runtime_error("IQS_BusTriggerStart failed with code " + std::to_string(ret));
        
        {
            std::lock_guard<std::mutex> lock(_buffer_mutex);

            _ring_buffer.clear();

            _rxSamples = 0;
            _bufferedSamples = 0;
            _deliveredSamples = 0;
            _droppedSamples = 0;
            _discardedSamples = 0;
            _overflowEvents = 0;
            _overflow_flag = false;
            _bufferTimestamp = 0;
            _bufferTicksPerSample = 0;
            _bufferTimestampValid = false;
        }

        SoapySDR_logf(
            SOAPY_SDR_INFO,
            "Starting RX worker with MTU %zu", _mtu);

        {
            std::lock_guard<std::mutex> bufferLock(_buffer_mutex);
            _rx_thread_running = true;
        }

        _rx_worker_thread = std::thread(
            &SoapyHarogic::_rx_thread, this);

    } catch (const std::exception &e) {

        {
            std::lock_guard<std::mutex> bufferLock(_buffer_mutex);
            _rx_thread_running = false;
        }

        _buffer_cv.notify_all();

        SoapySDR_logf(
            SOAPY_SDR_ERROR,
            "activateStream caught exception: %s",
            e.what());

        if (_dev_handle) {
            IQS_BusTriggerStop(&_dev_handle);
            Device_Close(&_dev_handle);
            _dev_handle = nullptr;
        }

        _mtu = 0;

        return SOAPY_SDR_STREAM_ERROR;
    }
    return 0;
}

int SoapyHarogic::deactivateStream(
    SoapySDR::Stream *, const int, const long long)
{
    std::lock_guard<std::mutex> lifecycleLock(_lifecycle_mutex);

    return _deactivate_stream();
}

    // Caller must hold _lifecycle_mutex.
int SoapyHarogic::_deactivate_stream()
{
    {
        std::lock_guard<std::mutex> bufferLock(_buffer_mutex);
        _rx_thread_running = false;
    }

    _buffer_cv.notify_all();

    const bool hadWorker = _rx_worker_thread.joinable();

    if (hadWorker)
        _rx_worker_thread.join();

    std::lock_guard<std::mutex> lock(_device_mutex);

    if (!hadWorker && !_dev_handle)
        return 0;

    if (_dev_handle) {
        IQS_BusTriggerStop(&_dev_handle);
        Device_Close(&_dev_handle);
        _dev_handle = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(_buffer_mutex);

        SoapySDR_log(SOAPY_SDR_INFO,
            "--- RX Stream Statistics ---");

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Received samples:  %" PRIu64, _rxSamples);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Buffered samples:  %" PRIu64, _bufferedSamples);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Delivered samples: %" PRIu64, _deliveredSamples);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Dropped samples:   %" PRIu64, _droppedSamples);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Discarded samples: %" PRIu64, _discardedSamples);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Overflow events:   %" PRIu64, _overflowEvents);

        SoapySDR_logf(SOAPY_SDR_INFO,
            "Remaining samples: %zu", _ring_buffer.size());

        SoapySDR_log(SOAPY_SDR_INFO,
            "----------------------------");
    }
    SoapySDR_log(SOAPY_SDR_INFO, "Stream deactivated");
    return 0;
}

int SoapyHarogic::readStream(
    SoapySDR::Stream *,
    void *const *buffs,
    const size_t numElems,
    int &flags,
    long long &timeNs,
    const long timeoutUs)
{
    std::unique_lock<std::mutex> lock(_buffer_mutex);

    flags = 0;

    if (!_buffer_cv.wait_for(
            lock,
            std::chrono::microseconds(timeoutUs),
            [&] {
                return _overflow_flag.load() ||
                       _ring_buffer.size() >= numElems ||
                       !_rx_thread_running;
            })) {

        return SOAPY_SDR_TIMEOUT;
    }

    if (_overflow_flag.exchange(false)) {

        _discardedSamples += _ring_buffer.size();

        _ring_buffer.clear();

        _bufferTimestamp = 0;
        _bufferTicksPerSample = 0;
        _bufferTimestampValid = false;

        ++_overflowEvents;

        return SOAPY_SDR_OVERFLOW;
    }

    if (!_rx_thread_running &&
        _ring_buffer.size() < numElems) {

        return SOAPY_SDR_STREAM_ERROR;
    }

    const size_t samplesRead =
        _ring_buffer.read(
            static_cast<std::complex<float>*>(buffs[0]),
            numElems);

    _deliveredSamples += samplesRead;

    if (samplesRead > 0 && _bufferTimestampValid) {

        timeNs = static_cast<long long>(
            _bufferTimestamp * HTRA_TIMER_TICK_NS);

        flags |= SOAPY_SDR_HAS_TIME;

        _bufferTimestamp +=
            static_cast<uint64_t>(samplesRead)
            * _bufferTicksPerSample;
    }

    if (_ring_buffer.size() == 0) {
        _bufferTimestampValid = false;
    }

    return static_cast<int>(samplesRead);
}

void SoapyHarogic::_rx_thread() {
    SoapySDR_log(SOAPY_SDR_INFO, "RX worker thread started.");
    std::vector<std::complex<float>> temp_buf;
    IQStream_TypeDef iqs{};


    uint64_t timestampChecks = 0;
    uint64_t timestampErrors = 0;
    uint64_t missingSamples = 0;
    uint64_t timestampAnomalies = 0;

    uint64_t previousTimestamp = 0;
    uint64_t timestampDelta = 0;
    uint32_t previousPacketSamples = 0;
    bool timestampValid = false;
    uint64_t previousConfigurationGeneration = 0;

    uint64_t rateSamples = 0;
    auto rateStart = std::chrono::steady_clock::now();

    try {
        while (_rx_thread_running) {

            std::unique_lock<std::mutex> deviceLock(_device_mutex);

            if (!_rx_thread_running || !_dev_handle)
                break;

            if (previousConfigurationGeneration !=
                _configurationGeneration) {

                previousConfigurationGeneration =
                    _configurationGeneration;

                timestampValid = false;
                previousTimestamp = 0;
                previousPacketSamples = 0;

                rateSamples = 0;
                rateStart = std::chrono::steady_clock::now();
            }

            int ret = IQS_GetIQStream_PM1(&_dev_handle, &iqs);

                if (!_rx_thread_running) break;
                if (ret < 0) {
                    if (ret == APIRETVAL_WARNING_BusTimeOut) { SoapySDR_log(SOAPY_SDR_SSI, "T"); continue; }
                    if (ret == APIRETVAL_WARNING_IFOverflow) {
                        SoapySDR_log(
                            SOAPY_SDR_WARNING,
                            "Harogic IF overload");
                        continue;
                    }
                    SoapySDR_logf(SOAPY_SDR_ERROR, "Fatal streaming error: %d. Worker thread stopping.", ret);
                    break;
                }

                uint32_t packetSamples = iqs.IQS_StreamInfo.PacketSamples;

                if (packetSamples == 0 || iqs.AlternIQStream == nullptr) continue;


                bool timestampDiscontinuity = false;

                const uint64_t timestamp =
                    iqs.IQS_TriggerInfo.SysTimerCountOfFirstDataPoint;

                const double actualSampleRate =
                    iqs.IQS_StreamInfo.IQSampleRate;

                const uint64_t ticksPerSample =
                    std::isfinite(actualSampleRate) && actualSampleRate > 0.0
                        ? static_cast<uint64_t>(
                            std::llround(HTRA_TIMER_FREQUENCY_HZ / actualSampleRate))
                        : 0;

                if (timestampValid && actualSampleRate > 0.0) {



                    if (ticksPerSample > 0) {

                        ++timestampChecks;

                        const uint64_t expectedDelta =
                            static_cast<uint64_t>(previousPacketSamples)
                            * ticksPerSample;

                        if (timestamp >= previousTimestamp) {

                            timestampDelta = timestamp - previousTimestamp;

                            if (timestampDelta != expectedDelta) {

                                ++timestampErrors;
                                timestampDiscontinuity = true;
                                if (timestampDelta > expectedDelta &&
                                    (timestampDelta - expectedDelta)
                                        % ticksPerSample == 0) {

                                    missingSamples +=
                                        (timestampDelta - expectedDelta)
                                        / ticksPerSample;

                                } else {
                                    ++timestampAnomalies;
                                }
                            }

                        } else {
                            ++timestampErrors;
                            timestampDiscontinuity = true;
                            ++timestampAnomalies;
                        }
                    }
                }

                previousTimestamp = timestamp;
                previousPacketSamples = packetSamples;
                timestampValid = true;

                if (temp_buf.size() != packetSamples)
                    temp_buf.resize(packetSamples);

                switch (_profile.DataFormat) {
                    case Complex8bit: {
                        const auto* in =
                            static_cast<const int8_t*>(iqs.AlternIQStream);

                        for (size_t i = 0; i < packetSamples; ++i) {
                            temp_buf[i] = std::complex<float>(
                                in[2 * i]     / 128.0f,
                                in[2 * i + 1] / 128.0f);
                        }
                        break;
                    }

                    case Complex16bit: {
                        const auto* in =
                            static_cast<const int16_t*>(iqs.AlternIQStream);

                        for (size_t i = 0; i < packetSamples; ++i) {
                            temp_buf[i] = std::complex<float>(
                                in[2 * i]     / 32768.0f,
                                in[2 * i + 1] / 32768.0f);
                        }
                        break;
                    }

                    case Complex32bit: {
                        const auto* in =
                            static_cast<const int32_t*>(iqs.AlternIQStream);

                        for (size_t i = 0; i < packetSamples; ++i) {
                            temp_buf[i] = std::complex<float>(
                                static_cast<float>(in[2 * i])
                                    / 2147483648.0f,
                                static_cast<float>(in[2 * i + 1])
                                    / 2147483648.0f);
                        }
                        break;
                    }

                    default:
                        throw std::runtime_error(
                            "Unsupported hardware IQ format");
                }


                std::unique_lock<std::mutex> lock(_buffer_mutex);

                _rxSamples += packetSamples;

                if (timestampDiscontinuity) {
                    _overflow_flag = true;

                    SoapySDR_log(
                        SOAPY_SDR_WARNING,
                        "Harogic hardware timestamp discontinuity");
                }

                if (_overflow_flag.load()) {

                    // Wait for readStream to recover from overflow.
                    _droppedSamples += packetSamples;

                } else if (_ring_buffer.write(
                    temp_buf.data(), packetSamples)) {

                    if (_ring_buffer.size() == packetSamples) {

                        _bufferTimestamp = timestamp;
                        _bufferTicksPerSample = ticksPerSample;
                        _bufferTimestampValid = ticksPerSample > 0;
                    }

                    _bufferedSamples += packetSamples;
                } else {

                    _droppedSamples += packetSamples;
                    _overflow_flag = true;

                    SoapySDR_log(
                        SOAPY_SDR_SSI, "O");
                }

                lock.unlock();
                deviceLock.unlock();

                _buffer_cv.notify_one();

                // Measure actual incoming sample rate
                rateSamples += packetSamples;

                auto now = std::chrono::steady_clock::now();

                double elapsed =
                    std::chrono::duration<double>(now - rateStart).count();

                if (elapsed >= 1.0) {

                SoapySDR_logf(
                    SOAPY_SDR_INFO,
                    "Timestamp checks: %" PRIu64
                    ", Errors: %" PRIu64
                    ", Missing samples: %" PRIu64
                    ", Anomalies: %" PRIu64,
                    timestampChecks,
                    timestampErrors,
                    missingSamples,
                    timestampAnomalies);

                    SoapySDR_logf(
                        SOAPY_SDR_INFO,
                        "Actual RX rate: %.6f MS/s",
                        rateSamples / elapsed / 1e6);

                    rateSamples = 0;
                    rateStart = now;
                }



                
            }
        } catch (const std::exception &e) {
            SoapySDR_logf(
                SOAPY_SDR_ERROR,
                "RX worker exception: %s",
                e.what());

        } catch (...) {
            SoapySDR_log(
                SOAPY_SDR_ERROR,
                "RX worker caught unknown exception");
        }
    {
        std::lock_guard<std::mutex> bufferLock(_buffer_mutex);
        _rx_thread_running = false;
    }

    _buffer_cv.notify_all();

    SoapySDR_logf(
        SOAPY_SDR_DEBUG,
        "Final timestamp statistics: "
        "Checks=%" PRIu64
        ", Errors=%" PRIu64
        ", Missing samples=%" PRIu64
        ", Anomalies=%" PRIu64,
        timestampChecks,
        timestampErrors,
        missingSamples,
        timestampAnomalies);

    SoapySDR_log(SOAPY_SDR_INFO, "RX worker thread finished.");
}

SoapySDR::ArgInfoList SoapyHarogic::getSettingInfo(void) const {
    std::lock_guard<std::mutex> lock(_device_mutex);
    SoapySDR::ArgInfoList infos;
    SoapySDR::ArgInfo gain_strat_arg;
    gain_strat_arg.key = "gain_strategy";
    gain_strat_arg.name = "Gain Strategy";
    gain_strat_arg.type = SoapySDR::ArgInfo::STRING;
    gain_strat_arg.options = {"Low Noise", "High Linearity"};
    gain_strat_arg.value = (_gain_strategy == LowNoisePreferred) ? "Low Noise" : "High Linearity";
    infos.push_back(gain_strat_arg);
    SoapySDR::ArgInfo lo_mode_arg;
    lo_mode_arg.key = "lo_mode";
    lo_mode_arg.name = "LO Mode";
    lo_mode_arg.type = SoapySDR::ArgInfo::STRING;
    lo_mode_arg.options = {"Auto", "Speed", "Spurs", "Phase Noise"};
    lo_mode_arg.value = "Auto";
    infos.push_back(lo_mode_arg);
    return infos;
}
void SoapyHarogic::writeSetting(const std::string &key, const std::string &value) {
    std::lock_guard<std::mutex> lock(_device_mutex);
    if (key == "gain_strategy") _gain_strategy = (value == "Low Noise") ? LowNoisePreferred : HighLinearityPreferred;
    else if (key == "lo_mode") {
        if (value == "Speed") _lo_mode = LOOpt_Speed;
        else if (value == "Spurs") _lo_mode = LOOpt_Spur;
        else if (value == "Phase Noise") _lo_mode = LOOpt_PhaseNoise;
        else _lo_mode = LOOpt_Auto;
    }
    if (_rx_thread_running) _apply_settings();
}
std::string SoapyHarogic::readSetting(const std::string &key) const {
    std::lock_guard<std::mutex> lock(_device_mutex);
    if (key == "gain_strategy") return (_gain_strategy == LowNoisePreferred) ? "Low Noise" : "High Linearity";
    if (key == "lo_mode") {
        if (_lo_mode == LOOpt_Speed) return "Speed";
        if (_lo_mode == LOOpt_Spur) return "Spurs";
        if (_lo_mode == LOOpt_PhaseNoise) return "Phase Noise";
        return "Auto";
    }
    return "";
}

std::vector<std::string> SoapyHarogic::listAntennas(const int, const size_t) const {
    std::vector<std::string> antennas;
    for(const auto& pair : _rx_ports) antennas.push_back(pair.first);
    return antennas;
}
void SoapyHarogic::setAntenna(const int, const size_t, const std::string &name) {
    std::lock_guard<std::mutex> lock(_device_mutex);
    if (_rx_ports.find(name) == _rx_ports.end()) throw std::runtime_error("Invalid antenna name: " + name);
    _antenna = name;
    if (_rx_thread_running) _apply_settings();
}
std::string SoapyHarogic::getAntenna(const int, const size_t) const { std::lock_guard<std::mutex> lock(_device_mutex); return _antenna; }

std::vector<std::string> SoapyHarogic::listGains(const int, const size_t) const { return {"REF", "PREAMP", "IF_AGC"}; }
bool SoapyHarogic::hasGainMode(const int, const size_t) const { return false; }
void SoapyHarogic::setGainMode(const int, const size_t, const bool) {}
bool SoapyHarogic::getGainMode(const int, const size_t) const { return false; }
void SoapyHarogic::setGain(const int dir, const size_t chan, const double value) { this->setGain(dir, chan, "REF", value); }
double SoapyHarogic::getGain(const int dir, const size_t chan) const { return this->getGain(dir, chan, "REF"); }
SoapySDR::Range SoapyHarogic::getGainRange(const int dir, const size_t chan) const { return this->getGainRange(dir, chan, "REF"); }

void SoapyHarogic::setGain(
    const int,
    const size_t,
    const std::string &name,
    const double value)
{
    std::lock_guard<std::mutex> lock(_device_mutex);

    if (!std::isfinite(value))
        throw std::invalid_argument(
            "Invalid gain value");

    if (name == "REF") {

        if (value < -100.0 || value > 7.0)
            throw std::invalid_argument(
                "Reference level out of range");

        const int level = static_cast<int>(value);

        if (_ref_level == level)
            return;

        _ref_level = level;

    } else if (name == "PREAMP") {

        const auto mode =
            (value > 0.5) ? AutoOn : ForcedOff;

        if (_preamp_mode == mode)
            return;

        _preamp_mode = mode;

    } else if (name == "IF_AGC") {

        const bool enabled = value > 0.5;

        if (_if_agc == enabled)
            return;

        _if_agc = enabled;

    } else {
        throw std::invalid_argument(
            "Unknown gain name: " + name);
    }

    if (_rx_thread_running)
        _apply_settings();
}

double SoapyHarogic::getGain(const int, const size_t, const std::string &name) const {
    std::lock_guard<std::mutex> lock(_device_mutex);
    if (name == "REF") return _ref_level;
    if (name == "PREAMP") return (_preamp_mode == AutoOn) ? 1.0 : 0.0;
    if (name == "IF_AGC") return _if_agc ? 1.0 : 0.0;
    return 0;
}
SoapySDR::Range SoapyHarogic::getGainRange(const int, const size_t, const std::string &name) const {
    if (name == "REF") return SoapySDR::Range(-100.0, 7.0);
    if (name == "PREAMP" || name == "IF_AGC") return SoapySDR::Range(0.0, 1.0);
    return SoapySDR::Range(0.0, 0.0);
}


void SoapyHarogic::setFrequency(
    const int,
    const size_t,
    const std::string &,
    const double frequency,
    const SoapySDR::Kwargs &)
{
    std::lock_guard<std::mutex> lock(_device_mutex);

    if (!std::isfinite(frequency) ||
        frequency < MIN_FREQ ||
        frequency > MAX_FREQ)
        throw std::invalid_argument(
            "Frequency out of range");

    if (_center_freq == frequency)
        return;

    _center_freq = frequency;

    if (_rx_thread_running)
        _apply_settings();
}

double SoapyHarogic::getFrequency(
    const int, const size_t, const std::string &) const
{
    std::lock_guard<std::mutex> lock(_device_mutex);
    return _center_freq;
}
std::vector<std::string> SoapyHarogic::listFrequencies(const int, const size_t) const { return {"RF"}; }
SoapySDR::RangeList SoapyHarogic::getFrequencyRange(
    const int, const size_t, const std::string &) const
{
    return {SoapySDR::Range(MIN_FREQ, MAX_FREQ)};
}

void SoapyHarogic::setSampleRate(
    const int,
    const size_t,
    const double rate)
{
    std::lock_guard<std::mutex> lock(_device_mutex);

    if (!std::isfinite(rate) || rate <= 0.0)
        throw std::invalid_argument(
            "Invalid sample rate");

    const auto it = std::find_if(
        _available_sample_rates.begin(),
        _available_sample_rates.end(),
        [rate](double supportedRate) {
            return std::abs(supportedRate - rate)
                <= supportedRate * 1e-9;
        });

    if (it == _available_sample_rates.end())
        throw std::invalid_argument(
            "Unsupported sample rate: " +
            std::to_string(rate));

    if (_sample_rate == *it)
        return;

    _sample_rate = *it;

    if (_rx_thread_running)
        _apply_settings();
}

double SoapyHarogic::getSampleRate(const int, const size_t) const { std::lock_guard<std::mutex> lock(_device_mutex); return _sample_rate; }
std::vector<double> SoapyHarogic::listSampleRates(const int, const size_t) const { return _available_sample_rates; }


void SoapyHarogic::_apply_settings()
{
    // Caller must hold _device_mutex.
    if (!_dev_handle || !_rx_thread_running)
        return;

    SoapySDR_log(
        SOAPY_SDR_INFO,
        "--- Applying Settings Update ---");

    try {
        IQS_Profile_TypeDef requestedProfile = _profile;
        IQS_Profile_TypeDef actualProfile{};
        IQS_StreamInfo_TypeDef info{};

        requestedProfile.DataFormat =
            _select_hardware_format();

        requestedProfile.CenterFreq_Hz = _center_freq;
        requestedProfile.RefLevel_dBm = _ref_level;

        requestedProfile.DecimateFactor =
            static_cast<uint32_t>(
                _available_sample_rates[0] / _sample_rate);

        requestedProfile.RxPort = _rx_ports.at(_antenna);
        requestedProfile.GainStrategy = _gain_strategy;
        requestedProfile.Preamplifier = _preamp_mode;
        requestedProfile.EnableIFAGC = _if_agc;
        requestedProfile.LOOptimization = _lo_mode;

        int ret = IQS_BusTriggerStop(&_dev_handle);

        if (ret != 0)
            throw std::runtime_error(
                "IQS_BusTriggerStop failed: " +
                std::to_string(ret));

        ret = IQS_Configuration(
            &_dev_handle,
            &requestedProfile,
            &actualProfile,
            &info);

        if (ret != 0)
            throw std::runtime_error(
                "IQS_Configuration failed: " +
                std::to_string(ret));

        if (info.PacketSamples == 0)
            throw std::runtime_error(
                "Device returned an MTU of 0 samples");

        _profile = actualProfile;
        _mtu = info.PacketSamples;

        {
            std::lock_guard<std::mutex>
                bufferLock(_buffer_mutex);

            _discardedSamples += _ring_buffer.size();
            _ring_buffer.clear();

            _bufferTimestamp = 0;
            _bufferTicksPerSample = 0;
            _bufferTimestampValid = false;

            // Report the intentional discontinuity.
            _overflow_flag = true;
        }

        ret = IQS_BusTriggerStart(&_dev_handle);

        if (ret != 0)
            throw std::runtime_error(
                "IQS_BusTriggerStart failed: " +
                std::to_string(ret));

        ++_configurationGeneration;

        _buffer_cv.notify_all();

        SoapySDR_logf(
            SOAPY_SDR_INFO,
            "Settings applied: %.6f MHz, %.6f MS/s, "
            "%d dBm, MTU=%zu",
            _profile.CenterFreq_Hz / 1e6,
            _sample_rate / 1e6,
            static_cast<int>(_profile.RefLevel_dBm),
            _mtu);

    } catch (...) {

        {
            std::lock_guard<std::mutex>
                bufferLock(_buffer_mutex);

            _rx_thread_running = false;

            _discardedSamples += _ring_buffer.size();
            _ring_buffer.clear();

            _bufferTimestamp = 0;
            _bufferTicksPerSample = 0;
            _bufferTimestampValid = false;
            _overflow_flag = false;
        }

        _buffer_cv.notify_all();

        SoapySDR_log(
            SOAPY_SDR_ERROR,
            "Runtime reconfiguration failed");

        throw;
    }
}


static SoapySDR::KwargsList findHarogic(const SoapySDR::Kwargs &args) {
    SoapySDR::KwargsList results;

    const std::string interfaceArg = getFirstArg(args, {"interface", "physical_interface"});
    const std::string deviceArg = getFirstArg(args, {"device", "device_number", "device_num", "index"});
    const std::string ipFilter = getFirstArg(args, {"ip", "ip_address", "address"});
    const std::string serialFilter = getFirstArg(args, {"serial"});

    std::string interfaceFilter;
    if (!interfaceArg.empty()) interfaceFilter = normalizeInterface(interfaceArg);
    else if (!ipFilter.empty()) interfaceFilter = "ETH";
    else if (!deviceArg.empty()) interfaceFilter = "USB";

    const bool searchUSB = interfaceFilter.empty() || interfaceFilter == "USB";
    const bool searchETH = interfaceFilter.empty() || interfaceFilter == "ETH";

    if (searchUSB) {
        BootProfile_TypeDef profile = makeBootProfile("USB", "192.168.1.100", false);
        void* dev = nullptr;
        BootInfo_TypeDef binfo{};
        const int requestedDevice = parseDeviceNumber(deviceArg, -1);

        for (int i = 0; i < 128; i++) {
            if (requestedDevice >= 0 && i != requestedDevice) continue;

            binfo = {};
            const int status = Device_Open(&dev, i, &profile, &binfo);
            if (!deviceOpenSucceeded(status)) {
                if (requestedDevice >= 0) break;
                // Keep the original contiguous USB enumeration behavior.
                break;
            }

            const std::string serial = uidToString(binfo.DeviceInfo.DeviceUID);
            if (serialFilter.empty() || serialFilter == serial) {
                SoapySDR::Kwargs dev_info;
                dev_info["serial"] = serial;
                dev_info["label"] = "Harogic USB " + serial;
                dev_info["driver"] = "Harogic";
                dev_info["interface"] = "USB";
                dev_info["device"] = std::to_string(i);
                results.push_back(dev_info);
            }

            Device_Close(&dev);
            dev = nullptr;
            if (requestedDevice >= 0) break;
        }
    }

    if (searchETH) {
        uint8_t count = 0;
        NetworkDeviceInfo_TypeDef networkInfo[64] = {};
        uint8_t localIP[4] = {};
        uint8_t localMask[4] = {};
        bool matchedRequestedIP = false;

        const int status = Device_GetNetworkDeviceList(&count, networkInfo, localIP, localMask);
        if (status == 0) {
            for (uint8_t i = 0; i < count; ++i) {
                const std::string ip = ipv4ToString(networkInfo[i].IPAddress);
                const std::string serial = uidToString(networkInfo[i].DeviceUID);

                if (!ipFilter.empty() && ip != ipFilter) continue;
                if (!serialFilter.empty() && serial != serialFilter) continue;

                SoapySDR::Kwargs dev_info;
                dev_info["serial"] = serial;
                dev_info["label"] = "Harogic ETH " + serial + " (" + ip + ")";
                dev_info["driver"] = "Harogic";
                dev_info["interface"] = "ETH";
                dev_info["ip"] = ip;
                results.push_back(dev_info);
                if (!ipFilter.empty() && ip == ipFilter) matchedRequestedIP = true;
            }
        } else if (interfaceFilter == "ETH") {
            SoapySDR_logf(SOAPY_SDR_DEBUG,
                          "Device_GetNetworkDeviceList returned %d", status);
        }

        // Direct IP operation should still be possible when UDP/broadcast network
        // discovery is filtered by the host/network. Device_Open will validate it.
        if (!ipFilter.empty() && !matchedRequestedIP) {
            uint8_t parsed[4] = {};
            if (!ipv4ToBytes(ipFilter, parsed)) {
                throw std::invalid_argument("invalid IPv4 address: " + ipFilter);
            }
            SoapySDR::Kwargs dev_info;
            dev_info["label"] = "Harogic ETH " + ipFilter;
            dev_info["driver"] = "Harogic";
            dev_info["interface"] = "ETH";
            dev_info["ip"] = ipFilter;
            if (!serialFilter.empty()) dev_info["serial"] = serialFilter;
            results.push_back(dev_info);
        }
    }

    return results;
}

static SoapySDR::Device *makeHarogic(const SoapySDR::Kwargs &args) {
    return new SoapyHarogic(args);
}

static SoapySDR::Registry registerHarogic("harogic", &findHarogic, &makeHarogic, SOAPY_SDR_ABI_VERSION);
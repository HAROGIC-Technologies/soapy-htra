# Windows x64 build and validation

The tested configuration is Windows x64, Visual Studio 2022 Build Tools,
CMake 3.31.6, Radioconda (SoapySDR 0.8.1-5, ABI 0.8), and HAROGIC HTRA SDK
and runtime 0.55.100. Obtain the Windows SDK separately from HAROGIC.
The Windows runtime binaries are not included in this contribution.

## Build

Open an x64 Developer PowerShell for Visual Studio 2022 at the repository root.
Adjust the paths to your installations. The explicit SDK paths below are the
validated build configuration.

```powershell
$radio = "C:/ProgramData/radioconda/Library"
$sdk = "C:/Development/HTRA_SDK_0.55.100/SA_Windows_API/x64/htra_api"
cmake -S .\soapy-htra -B build-win64-sdk100 -G "Visual Studio 17 2022" -A x64 "-DSoapySDR_DIR=$radio/cmake" "-DLibHTRA_INCLUDE_DIRS=$sdk" "-DLibHTRA_LIBRARIES=$sdk/htra_api.lib"
cmake --build build-win64-sdk100 --config Release --parallel
```

The CMake finder also supports Windows SDK discovery. Explicit paths avoid
ambiguity when multiple SDK versions are installed.

## Run

In the same PowerShell session:

```powershell
$release = (Resolve-Path .\build-win64-sdk100\Release).Path
Copy-Item "$sdk/*.dll" $release
$env:PATH = "$radio/bin;$release;" + $env:PATH
$env:SOAPY_SDR_PLUGIN_PATH = $release
SoapySDRUtil --info
SoapySDRUtil --probe="driver=harogic,interface=ETH,ip=192.168.1.100"
```

Replace the example IP address. Verify that HarogicSupport.dll is listed
from the intended build directory and the harogic factory is available.
Use matching SDK headers and runtime DLLs. Avoid loading another copy of
the Harogic module from the default SoapySDR module directory.

## Streaming behavior

The SoapySDR RX stream exposes normalized CF32 samples converted from native
CS8, CS16 or CS32 integer IQ. This is not absolute voltage calibration.
Hardware-derived stream timestamps use the 125 MHz timer observed on PXN90;
they are not UTC timestamps. The driver reports overflow on buffer loss
or intentional runtime reconfiguration, then resumes with a new timestamp
baseline. Frequency, reference level and supported sample rates can be
changed during streaming. Failed reconfiguration stops the stream rather
than automatically rolling back settings.

## Validation

See [hardware regression tests](tests/README.md).
Windows x64, PXN90 Ethernet and native CS16 were validated. Linux, USB,
other receivers and native CS8/CS32 were not revalidated. Stream activation
took about 5.6 seconds in the tested environment. Runtime reconfiguration
can discard buffered samples; this is reported as a discontinuity.

# Hardware regression tests

Requires Python with NumPy and SoapySDR bindings, the built HarogicSupport module,
matching HTRA runtime, and a reachable PXN90 Ethernet receiver. Close other receiver applications.
Run from the repository root, without Python optimization (`-O`).

```powershell
python tests/test_timestamps.py --ip 192.168.1.100
python tests/test_lifecycle.py --ip 192.168.1.100
python tests/test_reconfiguration.py --ip 192.168.1.100
python tests/test_overflow.py --ip 192.168.1.100
```

Replace the example IP with your receiver address. Tests use CF32 output and
15.625 MS/s (also 7.8125 MS/s during reconfiguration). They expect no unexpected
overflows or timestamp errors. The overflow test is a simpler diagnostic
also covered by the timestamp test. The three main tests passed on Windows x64
with HTRA SDK/runtime 0.55.100, SoapySDR 0.8.1-5 and native CS16 over Ethernet.
The revised scripts have been syntax checked but not rerun on hardware.

## Manual recovery test

`manual/test_recovery.py` requires a temporary, one-shot exception in the RX
worker after 1000 hardware timestamp checks. It expects a stream error and
then restarts the same stream without explicit deactivation. It is not a
regular release regression test and will fail on a healthy uninstrumented driver.
A prior instrumented build passed this test. Remove the injection after testing.

Linux, USB, native CS8/CS32, physical network disconnects and absolute amplitude
calibration were not validated in this test campaign.

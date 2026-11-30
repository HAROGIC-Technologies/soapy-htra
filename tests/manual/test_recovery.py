"""Manual fault-injection test; requires an instrumented driver, not the release DLL."""

import argparse
import time
import numpy as np
import SoapySDR
from SoapySDR import *

SAMPLE_RATE = 15625000
BLOCK_SIZE = 8192

parser = argparse.ArgumentParser(description="HAROGIC PXN90 Ethernet hardware test")
parser.add_argument("--ip", required=True, help="Receiver IPv4 address")
args = parser.parse_args()
sdr = SoapySDR.Device(
    f"driver=harogic,interface=ETH,ip={args.ip}"
)

sdr.setSampleRate(SOAPY_SDR_RX, 0, SAMPLE_RATE)
sdr.setFrequency(SOAPY_SDR_RX, 0, 100e6)
sdr.setGain(SOAPY_SDR_RX, 0, -10)

stream = sdr.setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32)
buffer = np.empty(BLOCK_SIZE, dtype=np.complex64)

try:
    print("\n--- Phase 1: Forced worker failure ---")

    ret = sdr.activateStream(stream)
    assert ret == 0, f"Activation failed: {ret}"

    deadline = time.monotonic() + 5.0
    fault_detected = False

    while time.monotonic() < deadline:
        result = sdr.readStream(
            stream, [buffer], BLOCK_SIZE,
            timeoutUs=1000000
        )

        if result.ret == SOAPY_SDR_STREAM_ERROR:
            fault_detected = True
            print("Expected stream error received")
            break

        if result.ret <= 0:
            raise RuntimeError(
                f"Unexpected error: {result.ret}"
            )

    assert fault_detected, "Expected fault not detected"

    print("\n--- Phase 2: Restart without deactivation ---")

    start = time.monotonic()
    ret = sdr.activateStream(stream)
    assert ret == 0, f"Restart failed: {ret}"

    print(f"Restart time: {time.monotonic()-start:.3f} s")

    samples = 0
    checks = 0
    previous_time = None
    previous_samples = 0

    deadline = time.monotonic() + 3.0

    while time.monotonic() < deadline:
        result = sdr.readStream(
            stream, [buffer], BLOCK_SIZE,
            timeoutUs=1000000
        )

        if result.ret <= 0:
            raise RuntimeError(
                f"Read after restart failed: {result.ret}"
            )

        assert result.flags & SOAPY_SDR_HAS_TIME

        if previous_time is not None:
            expected = round(
                previous_samples * 1e9 / SAMPLE_RATE
            )
            actual = result.timeNs - previous_time

            assert actual == expected, "Timestamp error"
            checks += 1

        previous_time = result.timeNs
        previous_samples = result.ret
        samples += result.ret

    assert checks > 0, "No timestamp checks performed"

    print(f"Samples after restart: {samples}")
    print(f"Timestamp checks: {checks}")
    print("RECOVERY TEST PASSED")

finally:
    sdr.deactivateStream(stream)
    sdr.closeStream(stream)

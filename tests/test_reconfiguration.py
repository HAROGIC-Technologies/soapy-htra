
import argparse
import time
import numpy as np
import SoapySDR
from SoapySDR import *

BLOCK_SIZE = 8192
RUN_TIME = 2.0

parser = argparse.ArgumentParser(description="HAROGIC PXN90 Ethernet hardware test")
parser.add_argument("--ip", required=True, help="Receiver IPv4 address")
args = parser.parse_args()
sdr = SoapySDR.Device(
    f"driver=harogic,interface=ETH,ip={args.ip}"
)

sdr.setSampleRate(SOAPY_SDR_RX, 0, 15625000)
sdr.setFrequency(SOAPY_SDR_RX, 0, 100e6)
sdr.setGain(SOAPY_SDR_RX, 0, -10)

stream = sdr.setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32)
buffer = np.empty(BLOCK_SIZE, dtype=np.complex64)


def read_samples(sample_rate, expected_overflows):

    samples = 0
    checks = 0
    overflows = 0
    previous_time = None
    previous_samples = 0

    deadline = time.monotonic() + RUN_TIME

    while time.monotonic() < deadline:

        result = sdr.readStream(
            stream, [buffer], BLOCK_SIZE,
            timeoutUs=1000000
        )

        if result.ret == SOAPY_SDR_OVERFLOW:
            overflows += 1
            previous_time = None
            print("SOAPY_SDR_OVERFLOW received")
            continue

        if result.ret <= 0:
            raise RuntimeError(
                f"Read error: {result.ret}"
            )

        if not result.flags & SOAPY_SDR_HAS_TIME:
            raise RuntimeError("Missing timestamp")

        if previous_time is not None:

            expected = round(
                previous_samples * 1e9 / sample_rate
            )

            actual = result.timeNs - previous_time

            if actual != expected:
                raise RuntimeError(
                    f"Timestamp error: "
                    f"{actual} != {expected}"
                )

            checks += 1

        previous_time = result.timeNs
        previous_samples = result.ret
        samples += result.ret

    print(f"Samples:          {samples}")
    print(f"Timestamp checks: {checks}")
    print(f"Overflows:        {overflows}")

    assert checks > 0, "No timestamp checks"

    assert overflows == expected_overflows, (
        f"Expected {expected_overflows} overflows, "
        f"received {overflows}"
    )

    print("PASS", flush=True)


def reconfigure(description, setter, value, sample_rate):

    print(f"\n--- {description} ---", flush=True)

    start = time.monotonic()

    setter(SOAPY_SDR_RX, 0, value)

    elapsed = time.monotonic() - start

    print(f"Reconfiguration time: {elapsed:.3f} s")
    print(f"Frequency: {sdr.getFrequency(SOAPY_SDR_RX, 0)}")
    print(f"Gain: {sdr.getGain(SOAPY_SDR_RX, 0)}")
    print(f"Sample rate: {sdr.getSampleRate(SOAPY_SDR_RX, 0)}")

    read_samples(sample_rate, 1)


try:
    ret = sdr.activateStream(stream)

    assert ret == 0, f"Activation failed: {ret}"

    print("\n--- Phase 1: Baseline ---")
    read_samples(15625000, 0)

    reconfigure(
        "Phase 2: Frequency change",
        sdr.setFrequency,
        105e6,
        15625000
    )

    reconfigure(
        "Phase 3: Gain change",
        sdr.setGain,
        -20,
        15625000
    )

    reconfigure(
        "Phase 4: Sample rate change",
        sdr.setSampleRate,
        7812500,
        7812500
    )

    reconfigure(
        "Phase 5: Restore sample rate",
        sdr.setSampleRate,
        15625000,
        15625000
    )

    print("\nALL RECONFIGURATION TESTS PASSED")

finally:
    sdr.deactivateStream(stream)
    sdr.closeStream(stream)

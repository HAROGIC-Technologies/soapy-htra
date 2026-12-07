
import argparse
import time
import numpy as np
import SoapySDR
from SoapySDR import *

SAMPLE_RATE = 15625000
BLOCK_SIZE = 8192
CYCLES = 5
RUN_TIME = 2.0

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
    for cycle in range(1, CYCLES + 1):

        print(f"\n--- Cycle {cycle}/{CYCLES} ---", flush=True)

        start = time.monotonic()
        ret = sdr.activateStream(stream)

        if ret != 0:
            raise RuntimeError(f"Activation failed: {ret}")

        print(f"Activation: {time.monotonic()-start:.3f} s")

        samples = 0
        checks = 0
        previous_time = None
        previous_samples = 0

        try:
            deadline = time.monotonic() + RUN_TIME

            while time.monotonic() < deadline:

                result = sdr.readStream(
                    stream, [buffer], BLOCK_SIZE,
                    timeoutUs=1000000
                )

                if result.ret <= 0:
                    raise RuntimeError(
                        f"Read error: {result.ret}"
                    )

                if not result.flags & SOAPY_SDR_HAS_TIME:
                    raise RuntimeError("Missing timestamp")

                if previous_time is not None:
                    expected = round(
                        previous_samples * 1e9 / SAMPLE_RATE
                    )

                    actual = result.timeNs - previous_time

                    if actual != expected:
                        raise RuntimeError(
                            f"Timestamp error: {actual} != {expected}"
                        )

                    checks += 1

                previous_time = result.timeNs
                previous_samples = result.ret
                samples += result.ret

        finally:
            start = time.monotonic()
            ret = sdr.deactivateStream(stream)

            print(
                f"Deactivation: {time.monotonic()-start:.3f} s"
            )

            if ret != 0:
                raise RuntimeError(f"Deactivation failed: {ret}")

        print(f"Samples: {samples}")
        print(f"Timestamp checks: {checks}")
        if checks <= 0:
            raise RuntimeError("No timestamp checks performed")
        print("PASS", flush=True)

        time.sleep(0.5)

finally:
    sdr.closeStream(stream)

print("\nALL LIFECYCLE TESTS PASSED")

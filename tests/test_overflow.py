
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


def read_samples(duration, expected_overflows):
    deadline = time.monotonic() + duration

    samples = 0
    overflows = 0
    timeouts = 0
    errors = 0

    while time.monotonic() < deadline:
        result = sdr.readStream(
            stream, [buffer], BLOCK_SIZE,
            timeoutUs=1000000
        )

        if result.ret > 0:
            samples += result.ret

        elif result.ret == SOAPY_SDR_OVERFLOW:
            overflows += 1
            print("SOAPY_SDR_OVERFLOW received", flush=True)

        elif result.ret == SOAPY_SDR_TIMEOUT:
            timeouts += 1

        else:
            errors += 1
            print("Stream error:", result.ret)
            break

    print(f"Samples:   {samples}")
    print(f"Overflows: {overflows}")
    print(f"Timeouts:  {timeouts}")
    print(f"Errors:    {errors}")


    if samples <= 0 or errors or timeouts or overflows != expected_overflows:
        raise RuntimeError("Unexpected streaming result")

try:
    ret = sdr.activateStream(stream)

    if ret != 0:
        raise RuntimeError(f"Activation failed: {ret}")

    print("\n--- Phase 1: Normal streaming ---", flush=True)
    read_samples(3, 0)

    print("\n--- Phase 2: Pause reading for 3 seconds ---",
          flush=True)
    time.sleep(3)

    print("\n--- Phase 3: Resume streaming ---", flush=True)
    read_samples(5, 1)

finally:
    sdr.deactivateStream(stream)
    sdr.closeStream(stream)

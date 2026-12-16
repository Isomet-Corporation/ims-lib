# Hardware-in-the-loop tests

`ims_hil_tests` runs against a real iMS system, on Ethernet by default or over another connection
module such as USB (CYUSB). It is built only when asked for, and is not registered with ctest, so
`ctest` and CI never run it.

## Build

```powershell
cmake -S . -B build-tests -DIMSLIB_BUILD_HIL_TESTS=ON      # add -DIMSLIB_BUILD_TESTS=ON for the unit tests too
cmake --build build-tests --config Release --target ims_hil_tests
```

## Run

```powershell
.\build-tests\tests\hil\Release\ims_hil_tests.exe                       # read-only tests
.\build-tests\tests\hil\Release\ims_hil_tests.exe --ims-allow-writes     # also load device memory
.\build-tests\tests\hil\Release\ims_hil_tests.exe --ims-interactive --gtest_filter=Hil/Interactive*
```

| Option | Environment | Meaning |
|---|---|---|
| `--ims-cm=MODULE` | `IMS_HIL_CM` | Connection module: `CM_ETH` (default), `CM_USBSS` (CYUSB), `CM_SERIAL` (RS422), etc. |
| `--ims-serial=SN` | `IMS_HIL_SERIAL` | System to test (default: the first found) |
| `--ims-nic=A.B.C.D` | `IMS_HIL_NIC` | Host interface to scan from (default: all) |
| `--ims-port=PORT` | `IMS_HIL_PORT` | Port to scan on a non-Ethernet module, e.g. `COM7` (default: every port) |
| `--ims-ip=A.B.C.D` | `IMS_HIL_IP` | Device address for the wire tests (default: from discovery) |
| `--ims-allow-writes` | `IMS_HIL_ALLOW_WRITES=1` | Run the tests that load volatile device memory |
| `--ims-allow-output` | `IMS_HIL_ALLOW_OUTPUT=1` | Reserved for tests that change the RF output (none yet) |
| `--ims-interactive` | `IMS_HIL_INTERACTIVE=1` | Run the tests that ask the operator to unplug the network cable |
| `--ims-soak=SECONDS` | `IMS_HIL_SOAK_SECONDS` | Length of each soak test (default 10) |

GoogleTest options (`--gtest_filter`, `--gtest_repeat`, `--gtest_output=xml:...`) work as usual.

**Other connections:** with `--ims-cm=CM_USBSS` the suite scans USB only; with
`--ims-cm=CM_SERIAL --ims-port=COM7` it scans that serial port only. The raw TCP firmware
tests (`FirmwareV2*`, `FirmwareConnectBack`), the second-client and interrupt-port tests and the
cable-unplug tests are Ethernet only and are skipped. The harness checks at start-up whether the
connection negotiates v2, and skips the V2 tests if it doesn't.

**Windows Firewall:** the device connects back to the host on TCP 28245 when a message
connection opens. Firmware that doesn't advertise `PVER: 2` in its discovery reply answers no
messages until that connection is made, and v1 connections always need it for interrupts. (A
library v2 connection to a device that advertises `PVER: 2` doesn't listen on 28245 at all;
see the `FirmwareConnectBack` and `LibraryLinkConnections.V2ConnectsWithoutInterruptPort`
tests.) If Windows asks
whether `ims_hil_tests.exe` may accept connections, allow it on the network the system is on.
If the prompt was dismissed, Windows adds a *block* rule, and every wire test fails with "the
device did not connect back to port 28245". Change that rule to *allow* (Windows Defender
Firewall → Inbound Rules → `ims_hil_tests`).

## What the tests cover

The suite does both black-box and white-box testing, in one executable.

| Suite | File | Box | What it checks |
|---|---|---|---|
| `Hil/PublicApi.*/V1,V2` | `hil_public_api.cpp` | black | Public API queries (identity, clock reference, temperatures, logged hours, VCO, compensation scope), bursts, threads, heartbeat, reconnects. Each test runs under v1 and v2. |
| `PublicApiCrossProtocol` | `hil_public_api.cpp` | black | The same answers under v1 and v2 |
| `Hil/PublicBulk.*/V1,V2` | `hil_public_bulk.cpp` | black | Compensation table download and verify, image download, verify and erase, tone buffer download, an image played to the end to check that its "image finished" interrupt reaches the application (on v2 inline, with no interrupt port) (`--ims-allow-writes`) |
| `FirmwareV2.*`, `FirmwareV2Synth.*` | `hil_wire_v2.cpp` | white | The firmware against the v2 spec, over a raw TCP connection: PINFO, the spec test vector, framing errors, every status code, payload and address limits, v1 and v2 on one link, MAX_INFLIGHT, synth relay, reconnections, round-trip times, soak |
| `Hil/LibraryLink.*/V1,V2`, `LibraryLinkConnections` | `hil_library_link.cpp` | white | The library's connection code over the real link: negotiation, pipelined and multi-threaded requests checked for misattributed replies, reconnects alternating protocols, a second client taking over the device (the library reports `CONNECTION_LOST`), v1/v2 throughput |
| `Hil/Interactive.*/V1,V2` | `hil_interactive.cpp` | white | Network cable unplugged during traffic (no misattributed replies; traffic resumes, or the library reports `CONNECTION_LOST` and a new connection works); connecting while unplugged fails cleanly, then works once replugged |

**Why both.** The black-box tests include only the installed public headers, so they test the
library as an application uses it. They run under both protocols, so they also show that v2
changes nothing an application can see. They can't tell which protocol carried a request, or
check a status code the library maps away. The white-box tests do that: they build frames by hand
to check the firmware against the spec, and drive the library's connection code directly. Both
link the same static copy of the library (`ims_testable`), so one build covers both. The harness
(`HilSystem.h`, `HilEvents.h`) exposes only public types. The protocol choice is set inside
`HilSystem.cpp` because there's no public setter yet.

Misattributed replies are detected by reading registers whose values are known and don't change:
magic numbers, FPGA version registers and the PINFO block. Every reply must carry its own
register's value.

## Hardware needed

The iMS system alone: a controller and synthesiser, with no RF amplifier. The controller and
synthesiser are logically separate but physically joined (PCB header or one FPGA), so the
synthesiser can't be detached: the relay's synth-removal handling (NO_TARGET, RELAY_* in PINFO)
isn't tested on hardware. The diagnostics and external analogue input tests are skipped on the
iCSA, which has neither (its firmware answers those commands with UNKNOWN_CMD).

## Effect on the system

- **Default run:** reads, plus writes to the PINFO registers 176–185, which the firmware ignores.
  Constructing `Diagnostics` and `Auxiliary` writes their ADC configuration registers, as any
  application does. Scanning runs `IMSSystem::Initialise`, which deletes leftover
  enhanced-tone-mode scripts from the synthesiser filesystem, as any application does.
- **`--ims-allow-writes`:** replaces the synthesiser compensation table and local tone buffer,
  and adds then erases images in controller memory, playing one of them once at 0 % amplitude.
  These are volatile: restart the system to restore what it loads at power-on. No RF output
  change while RF is off.
- Nothing writes EEPROM, the filesystem (beyond the above), startup configuration or firmware.
- The device serves one message connection at a time. Don't run anything else on the system
  while the tests run.

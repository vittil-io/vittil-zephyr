# Vittil SDK for Zephyr

Crash reports from Zephyr devices in the field. When a device crashes, the
module sends the crash to [Vittil](https://vittil.io) on the next boot, where
it is decoded against your build's ELF: the cause, the backtrace with file
and line, the thread, the registers, the variables and the last log lines.

- Zephyr 3.6 to 4.5, and nRF Connect SDK 2.7 to 3.4.
- Arm Cortex-M3 and later.
- No C to write: two lines of configuration, and the module starts by
  itself.
- Your application brings up its own network (Wi-Fi, Ethernet, a modem);
  Vittil sends once it is up.

## Quickstart

Add Vittil to your own project, or try the example first.

### Add Vittil to your project

1. Add the module to the `projects:` list of your `west.yml`, then fetch it.

   ```yaml
       - name: vittil
         url: https://github.com/vittil-io/vittil-zephyr
         revision: v0.1.0
   ```

   ```
   west update vittil
   ```

2. Add these three lines to `prj.conf`. Your project key is on Settings in
   the Vittil app.

   ```
   CONFIG_VITTIL=y
   CONFIG_VITTIL_PROJECT_KEY="your project key"
   CONFIG_MBEDTLS_HEAP_SIZE=56000
   ```

3. Optional. To get a core dump, add a core dump partition. Without it, a
   crash arrives as a summary. In `prj.conf`:

   ```
   CONFIG_DEBUG_COREDUMP=y
   ```

   and in your board's overlay, here `boards/nrf7002dk_nrf5340_cpuapp.overlay`:

   ```dts
   &flash0 {
   	partitions {
   		coredump_partition: partition@f0000 {
   			compatible = "zephyr,mapped-partition";
   			label = "coredump-partition";
   			reg = <0x000f0000 0x10000>;
   		};
   	};
   };
   ```

   If your board's `partitions` node is `fixed-partitions`, leave the
   `compatible` line out. See [Core dump partition](#core-dump-partition).

4. Build and flash.

   ```
   west build -b nrf7002dk/nrf5340/cpuapp   # your board's name here
   west flash
   ```

   Once the device is on the network, it is Live on Devices in the Vittil
   app. The log says, after the first ping:

   ```
   vittil: ping delivered (HTTP 200), every 1800 s from here
   ```

5. To test, call `k_panic()` once. After the reboot, the crash is on
   Issues, decoded.

### Try the example

[examples/quickstart](examples/quickstart) is a complete project: it has
Vittil's lines, joins Wi-Fi, and crashes on purpose when you press the
board's button 1.

You need a Nordic nRF7002 DK, nRF Connect SDK 3.4, a Wi-Fi network (WPA2)
and your project key.

1. Get the example:

   ```
   git clone https://github.com/vittil-io/vittil-zephyr.git
   cd vittil-zephyr/examples/quickstart
   ```

2. Before anything else, fill in the three empty values in `prj.conf`. Its
   first lines are the lines of steps 2 and 3 above:

   ```
   CONFIG_VITTIL=y
   CONFIG_VITTIL_PROJECT_KEY="your project key"
   CONFIG_MBEDTLS_HEAP_SIZE=56000
   CONFIG_DEBUG_COREDUMP=y

   CONFIG_EXAMPLE_WIFI_SSID="your network"
   CONFIG_EXAMPLE_WIFI_PASSWORD="your password"
   ```

3. Connect the board by USB, then build and flash from a terminal that has
   your nRF Connect SDK environment:

   ```
   west build -b nrf7002dk/nrf5340/cpuapp
   west flash
   ```

   The example takes the module from this repo by path, so nothing is
   added to your `west.yml`.

4. Open the board's serial console (115200 baud). Once it shows
   `quickstart: press button 1 for a test crash` and
   `vittil: ping delivered (HTTP 200)`, your device shows Live on Devices
   in the Vittil app.

5. Press button 1. The device crashes and reboots:

   ```
   quickstart: button 1 pressed: test crash
   ...
   vittil: crash sent (<n> bytes), the stored dump erased
   ```

   The crash is on Issues, decoded against the ELF the build uploaded.

Not working? See [Troubleshooting the example](#troubleshooting-the-example).

## Troubleshooting the example

If the example does not connect, it keeps running offline and says what to
fix. Change the value in `prj.conf`, then build and flash again.

    wifi: no Wi-Fi name: set CONFIG_EXAMPLE_WIFI_SSID ...
      the network name is empty

    wifi: Wi-Fi password is N characters, a WPA password has at least 8 ...
      the password is too short to be right

    wifi: not on the network, joining again ...
      repeated: a wrong name or password, or the network out of reach

A key problem shows in the module's own lines, see [Log lines](#log-lines).

## How it works

- A crash is kept through the reboot: as a core dump in the flash partition
  when you have one (step 3), otherwise as a summary in RAM that Zephyr
  does not clear at boot.
- On the next boot, once the network is up, the module sends it to Vittil
  over https and erases it when the server answers. A send that fails is
  tried again.
- A summary holds the registers, the crashed thread's frames and the last
  log lines. A core dump adds every thread and your variables.
- Between crashes the device sends a small ping every 30 minutes, which is
  what shows it Live.
- The device's id is the hardware's own (Zephyr's hwinfo). Nothing to set.
- The module reboots the device after a fatal error, since a halted device
  cannot report. If your application sets `CONFIG_RESET_ON_FATAL_ERROR=y`,
  its handler reboots instead and no summary is taken; a stored core dump
  is sent as before.

## ELF upload

A crash is decoded against the ELF of the build that crashed. After the
link, the build runs `tools/elf_upload.py`, which sends `zephyr.elf` to
Vittil with the project key from the build's configuration. Nothing is
added to your build commands, and it works with sysbuild and without it.

- It never fails the build and never prints the key.
- It is skipped when the project key is empty.

To turn it off, set `CONFIG_VITTIL_ELF_UPLOAD=n`. An ELF can still be
uploaded by hand on the crash's Issue page (Upload ELF).

## Core dump partition

The partition is a flash partition with the node label `coredump_partition`.

- 64 KB is a good start, placed where your board's flash is free. The
  address and size in step 3 are an example for the nRF7002 DK.
- A dump that does not fit the partition is made smaller to fit. A
  partition too small for the least a dump needs gets the summary instead.
- Zephyr reads `app.overlay` only when the application has no board
  overlay. If you have `boards/<board>.overlay`, put the partition there.
  The file is named after the board with `_` in place of each `/`.
- With `CONFIG_DEBUG_COREDUMP=y` and no such partition, the build warns
  and goes on. No dump is stored, and a crash arrives as a summary.
- If your configuration already names a core dump backend (a
  `CONFIG_DEBUG_COREDUMP_BACKEND_...=y` line), that line wins: no dump is
  stored and a crash is sent as a summary. Remove the line to have the
  dump.

## nRF Connect SDK

The same five steps, with the entry in your application's `west.yml` beside
`nrf`.

- With Partition Manager on (the default up to 3.3 on the nRF52, nRF53,
  nRF91 and nRF54L), an overlay's partition is not read. Vittil adds
  `coredump_partition` to Partition Manager itself, 64 KB at the end of the
  internal flash, so step 3 is the `prj.conf` line alone.
  `CONFIG_VITTIL_PM_PARTITION_SIZE` changes the size. If your application
  has a `pm_static.yml`, name `coredump_partition` there (address, size,
  `region: flash_primary`) and yours is used.
- Under 2.7 the build stops on mbedTLS's incoming buffer, which is 4 bytes
  short of a TLS record there. Add the line its message names:
  `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384`.
- Under 3.0 to 3.3, if the log says "no TLS session with the server", add
  the lines Nordic's own `https_client` sample sets:

  ```
  CONFIG_MBEDTLS_LEGACY_CRYPTO_C=y
  CONFIG_MBEDTLS_RSA_C=y
  CONFIG_MBEDTLS_ECDH_C=y
  CONFIG_MBEDTLS_ECDSA_C=y
  CONFIG_MBEDTLS_ECP_DP_SECP256R1_ENABLED=y
  CONFIG_MBEDTLS_ECP_DP_SECP384R1_ENABLED=y
  ```

## Configuration

All of it is in `prj.conf`; `west build -t menuconfig` lists every option
under Vittil with its help.

    CONFIG_VITTIL_PROJECT_KEY       your project's key
    CONFIG_VITTIL_FW_VERSION        the firmware's version. Empty: the
                                    application's VERSION file
    CONFIG_VITTIL_SERVER_URL        https://app.vittil.io by default
    CONFIG_VITTIL_PING              the ping. n: the device sends its crash
                                    reports and nothing else
    CONFIG_VITTIL_PING_INTERVAL_S   seconds between pings, 60 to 86400
                                    (1800)
    CONFIG_VITTIL_LOG_TAIL_BYTES    how much of the log is kept for a crash
    CONFIG_VITTIL_ELF_UPLOAD        the build's ELF upload
    CONFIG_VITTIL_STACK_SIZE        the stack of the module's thread

To keep the key out of git, put its line in a file of its own and build
with `-DEXTRA_CONF_FILE=vittil.conf`.

### Https and its memory

Every request is https, through Zephyr's TLS sockets (mbedTLS). The server
is verified against two root certificates the module carries (in `roots/`).

The module gives mbedTLS its heap and buffers where your application sets
none, and values you already set are kept. The third line of step 2 is the
heap: Nordic boards under nRF Connect SDK 3.3 and older need it, and it is
in the step for everyone so the step has no condition. Where a size is too
small for a session, the build stops and names the line to add.

### Your own transport

An application that already has an HTTP path (its own client, its own
certificates, a modem's) can carry Vittil's requests itself, and the module
then links no socket, no HTTP client and no TLS:

```
CONFIG_VITTIL_TRANSPORT_APP=y
```

```c
#include <vittil.h>

VITTIL_TRANSPORT_DEFINE(my_begin, my_write, my_end);
```

The three functions are described in `include/vittil.h`.

### Without west

A local copy of this repo can be given to the build by path:

```
west build -b <board> -- -DEXTRA_ZEPHYR_MODULES=/path/to/vittil-zephyr
```

mbedTLS's defaults are then read before the module's, and the build names
the lines to add.

## Log lines

The module logs as `vittil`. The ones you will see most:

    ping delivered (HTTP 200), every 1800 s from here
    crash sent (<n> bytes), the stored dump erased
    crash summary sent (<n> bytes), the summary erased
    no project key (CONFIG_VITTIL_PROJECT_KEY): nothing is sent
    no TLS session with the server (error <n>): not reached, or its
    certificate not accepted

## License

Apache-2.0. See [LICENSE](LICENSE).

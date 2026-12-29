# dell-7820-fans
Shows and controls the fans of a Dell Precision 7820 Tower on Linux: two CPU
fans, three system fans and two rear fans. It can also switch them by CPU and
GPU temperature.

### Requirements
- The `dell_smm_hwmon` driver, which provides `/proc/i8k`. The `bios` level
  needs its option `fan_max=3`, see [Driver setup](#driver-setup).
- The `coretemp` driver for CPU temperatures.
- The NVIDIA driver, only if you want the GPU temperature.
- Root. The examples use `sudo`; leave it out if you are already root.

### Compile

```
gcc dell_7820_fan_tools.c -o dell_7820_fan_tools
```

With glibc older than 2.34, add `-ldl` at the end.

### Driver setup
Allow the `bios` level, now and after every reboot:

```
echo "options dell_smm_hwmon fan_max=3" | sudo tee /etc/modprobe.d/dell-smm-hwmon.conf
sudo modprobe -r dell_smm_hwmon
sudo modprobe dell_smm_hwmon
```

If `bios` stops working after a reboot, run `sudo update-initramfs -u` (Debian,
Ubuntu, Proxmox) and reboot again.

### Show fans and temperatures

```
sudo ./dell_7820_fan_tools          # once
sudo ./dell_7820_fan_tools watch    # every 5 seconds, until Ctrl+C
```

Each fan has its speed in RPM and the level the driver reports. Temperatures are
in Celsius. Example of `watch`:

```
cpu0:6269 (bios)
cpu1:6378 (bios)
sys0:884 (bios)
sys1:1580 (bios)
sys2:2026 (bios)
rear0:3968 (bios)
rear1:4004 (bios)
cpu0_temp:69
cpu1_temp:60
cpu0_load:30%
cpu1_load:20%
gpu0_temp:39
```

The CPU and rear fans had just gone from `high` to `bios` here. The level changes
at once, but the BIOS slows the fans down gradually.

The load is how busy each CPU was since the last refresh; 100% means all its cores
and threads are busy. Only `watch` shows it.

While the CPU and rear fans are on `high`, the BIOS moves the system fans from
`bios` to `medium` by itself, and back afterwards. Their speed was about the same
either way. They are then shown as `sys0:883 (set to bios, reports medium)`, or
only `(medium)` if this tool has not set them since the last reboot.

A value of `-1`, for example `gpu0_temp:-1`, means it could not be read.

`watch` never sets a fan, and stopping it leaves them as they are.

The GPU line appears only if the settings file has a `gpu` section.

### Set fans by hand

```
sudo ./dell_7820_fan_tools [FANS] LEVEL
```

| FANS | Which |
|---|---|
| `rear` | the two rear fans; used if you give no name |
| `sys` | the three system fans |
| `sys0` | the system fan that blows at the PCIe cards |
| `sys1`, `sys2` | the two system fans that blow at the CPUs, one name each |
| `cpu` | the two CPU fans |
| `all` | rear and system fans, **not** the CPU fans |

To set several at once, separate them with commas, without spaces: `cpu,rear`.
`all,cpu` is all seven fans.

| LEVEL | Number | Meaning |
|---|---|---|
| `low` | 0 | lowest; the driver calls it "off", so it may stop the fans |
| `medium` | 1 | medium |
| `high` | 2 | high |
| `bios` | 3 | automatic: the BIOS controls the fans |

You can use the number instead of the name.

Examples:

```
sudo ./dell_7820_fan_tools high         # rear fans
sudo ./dell_7820_fan_tools sys medium
sudo ./dell_7820_fan_tools sys0 high
sudo ./dell_7820_fan_tools all bios
sudo ./dell_7820_fan_tools cpu,rear high
sudo ./dell_7820_fan_tools all,cpu bios
```

After each change the tool waits a second and reads the level back. If a fan did
not take it, it tries again, three times in all, then prints an error.

Watch the temperatures when using `low`, above all for the CPU fans.

Only these levels can be set, not an exact RPM. Speeds seen on one 7820 at
`high`: CPU fans 6200-6600 RPM, system fans 3000-4300, rear fans 4000-4700.

### Automatic mode

```
sudo ./dell_7820_fan_tools auto
```

It checks the temperatures every 5 seconds until stopped with Ctrl+C or
`kill`. Closing the terminal or SSH session stops it too, unless you run it in
`tmux` or with `nohup`. With the supplied settings:

| Rule | Fans | `high` | Back to `bios` |
|---|---|---|---|
| Hottest CPU | CPU, rear | at 85 C or more for 15 seconds | at 70 C or less |
| GPU 0 | sys0, rear | at 80 C or more for 15 seconds | at 65 C or less |

Example:

```
Settings: /root/dell-7820-fans/dell-7820-fans.yaml
GPU 0 is NVIDIA GeForce RTX 3090
CPU: cpu+rear fans high from 85 C (after 15 s), bios from 70 C down
GPU: sys0+rear fans high from 80 C (after 15 s), bios from 65 C down
sys1+sys2 fans are left to the BIOS
CPU 80 C, GPU 39 C: cpu+sys+rear fans bios on 2026-12-25 14:02:10
CPU 90 C, GPU 40 C: cpu+rear fans high on 2026-12-25 14:05:26
CPU 70 C, GPU 40 C: cpu+rear fans bios on 2026-12-25 14:08:41
CPU 89 C, GPU 40 C: cpu+rear fans high on 2026-12-25 14:12:02
CPU 69 C, GPU 40 C: cpu+rear fans bios on 2026-12-25 14:15:18
```

After the start it prints a line only when it changes fans, with the temperatures
and the local date and time, or when something goes wrong. The dates and times
in this example are only illustrative.

- Between the two temperatures the fans keep the level they have. At start they
  get the `below_profile` level until a rule becomes hot.
- The 15 seconds start again if the temperature drops below the limit. Going back
  to `bios` has no delay.
- If both rules cover a fan, the hot rule wins. If both are hot, or neither is, the
  stronger level wins: `high`, then `bios`, `medium`, `low`.
- System fans in no rule are left to the BIOS: sys1 and sys2 here. `auto` sets them
  to `bios` when it starts and stops, and if it finds them on another level while
  all its fans should be on `bios`.
- `auto` prints the name of the GPU when it starts. Check that it is the card
  inside the case, and change `index` if not.
- If a temperature cannot be read at start, `auto` sets the fans in its rules to
  `high` and exits. If that happens later, the fans of that rule go to `high` at
  once, and stay there until it can be read again and is at or below `below`.
- When stopped, `auto` hands its fans, and the system fans in no rule, back to the
  BIOS, or leaves them on `high` if the BIOS does not take them. After `kill -9`
  or a crash they stay as they were.
- Only one `auto` can run at a time. If you set a fan by hand meanwhile, `auto`
  puts it back: at the next check if it should be on `high`, or once all its fans
  should be on `bios`. To change a fan for longer, change the settings.
- If a fan does not take a level, `auto` prints an error and keeps trying: at every
  check while a rule is hot, otherwise every 30 seconds.
- It does not start by itself after a reboot.

To use other fans than the settings file says, for both rules, put them first:
for example `sys0 auto` or `cpu,rear auto`. `auto` then leaves all other fans alone.

### Settings
`auto` uses the first of these it finds:

1. the file given on the command line: `auto FILE`
2. `/etc/dell-7820-fans.yaml`
3. `dell-7820-fans.yaml` next to the program
4. built-in defaults: the CPU rule above, and no GPU rule; the three system fans
   are left to the BIOS

`update.sh` replaces the file next to the program, so keep your own in `/etc`:

```
sudo cp dell-7820-fans.yaml /etc/
```

Restart `auto` after a change. Settings at the top of the file are the CPU rule.
Indented settings below `gpu:` are the GPU rule; without that section the GPU is
ignored.

| Setting | Values | CPU default | GPU default |
|---|---|---|---|
| `fans` | list of `cpu`, `rear`, `sys0`, `sys1`, `sys2`, `sys` | `[cpu, rear]` | `[sys0, rear]` |
| `above` | 20-95 C, higher than `below` | 85 | 80 |
| `above_profile` | `medium`, `high`, `bios` | `high` | `high` |
| `above_delay` | 0-300 seconds, in effect rounded up to a multiple of 5 | 15 | 15 |
| `below` | 20-95 C | 70 | 65 |
| `below_profile` | `low`, `medium`, `high`, `bios` | `bios` | `bios` |
| `index` | GPU number in `nvidia-smi` | - | 0 |

Only simple `setting: value` lines like those in the supplied file are
understood, not all of YAML. If a setting is wrong, `auto` says what and in which
file, and exits without changing the fans. The readout and `watch` use the same
file, but only to know which GPU to show; they report the error and go on.

To speed up sys1 and sys2 as well when the CPUs are hot:

```
fans: [cpu, rear, sys1, sys2]
```

### Update
Stop `auto` first: a running one stays on the old version until restarted.

```
bash ~/dell-7820-fans/update.sh
cd ~/dell-7820-fans
```

This deletes `~/dell-7820-fans`, clones it again and compiles it. Any local
changes in that folder are lost.

### Problems

| Message or symptom | What to do |
|---|---|
| `Cannot open /proc/i8k: No such file or directory` | `sudo modprobe dell_smm_hwmon` |
| `Cannot open /proc/i8k: Permission denied` | run it as root |
| `Fan ... is not on bios after 3 tries` | load the driver with `fan_max=3`, see [Driver setup](#driver-setup) |
| `Fan ... is not on ...` for another level | the BIOS or another program changed it back |
| `Cannot read CPU temperature` | `sudo modprobe coretemp` |
| `Cannot read GPU` or `Cannot read the temperature of GPU` | check that `nvidia-smi` works and `index` is right, or remove the `gpu` section |
| `Wrong list of fans` | use the names in [Set fans by hand](#set-fans-by-hand) with commas and no spaces, such as `cpu,rear`; no fan was changed |
| `auto is already running` | stop the other one first |
| `Note: auto is running and may change this again` | stop `auto` to control fans by hand, or change its settings |
| `... fans were on ...: setting bios again` | none needed: something moved the fans and `auto` corrected it |
| `... fans still report ...: leaving them` | `auto` gave up after three tries until its next change; look for another program that sets the fans |
| `Cannot lock /run/dell-7820-fans.lock` | run it as root |
| `sys` fans report `medium` while others are on `high` | normal, see [Show fans and temperatures](#show-fans-and-temperatures) |
| Fans change back by themselves | `auto` is running, or another program, such as CoolerControl, manages them: stop it, or set those fans to unmanaged there |

CoolerControl sees only four of the seven fans, because the kernel driver shows
it no more than that.

### Files in /run
`/run/dell-7820-fans.lock` makes sure only one `auto` runs.
`/run/dell-7820-fans.state` remembers the last level set for each fan, for the
readout. Both disappear at a reboot.

### Exit codes
0: done. 1: a fan or driver problem, or for `auto` also an unreadable temperature
at start or another `auto` running. 2: wrong arguments, or for `auto` wrong
settings.

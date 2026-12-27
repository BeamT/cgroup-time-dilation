# cgroup-time-dilation

Slows down time for a group of Linux processes, so that real, unmodified
programs can run against a network simulation that is slower than real time.

A simulated network has to keep up with the real programs attached to it. Once a
simulated second takes five real ones to compute, every timeout in those programs
fires too early and nothing connects any more. Instead of making the simulation
faster, this makes everything attached to it slower by the same factor. The
programs see an ordinary network and an ordinary clock.

There are three parts:

- **`kernel/`**, a Linux kernel module. Processes in a tagged cgroup see their
  clocks run `factor` times slower, and their sleeps and timeouts take `factor`
  times longer. It works below libc, so it covers any language runtime, and it
  leaves everything outside tagged cgroups alone.
- **`ns3/`**, an [ns-3](https://www.nsnam.org/) module: a realtime simulator that
  runs on the same slowed-down clock and accepts packets from the host at the
  right simulated time.
- **`src/time_dilation/`**, a Python package that tags containers, starts them so
  that they are dilated from their first clock read, and raises the factor when
  the simulation turns out to need more.

[docs/design.md](docs/design.md) explains how each of them works.

## What it does for a simulation

`examples/wifi_echo.py` connects two network namespaces to a simulated Wi-Fi
network that they share with other stations. In each, a client opens a TCP
connection every 0.2 seconds and gives up after 1 second, by its own clock. With
two other stations on the channel, on a machine that needs about 6 real seconds
per simulated second:

| Factor | Replies | Timeouts | Median time to connect and get a reply |
|-------:|--------:|---------:|---------------------------------------:|
|      1 |       0 |       14 |                                      - |
|     20 |      77 |        1 |                                   3 ms |

The one timeout is a client that started before its station had joined the
network. This was measured in an emulated virtual machine, which is why so small
a network is already too slow.

## Requirements

- x86_64 Linux with cgroup v2, and root
- A kernel with the vDSO clock layout introduced in 6.15. The tests pass on
  Ubuntu's 6.17 and 7.0 kernels, and the module was developed on 6.18
- Kernel headers, gcc and make
- For the simulator, ns-3.44. For the Python package, Python 3.10 or later

The module hooks internal kernel functions, so **run the tests against your
kernel first**. They boot it in a virtual machine and don't touch your own:

```
sudo apt install qemu-system-x86 busybox-static cpio
sudo tests/vm/run.sh /boot/vmlinuz-$(uname -r) /lib/modules/$(uname -r)/build
```

## Using the kernel module

```
make -C kernel
sudo insmod kernel/time_dilation.ko
```

The control file is `/proc/time_dilation`. A cgroup's id is the inode number of
its directory, and the factor is given in thousandths:

```
sudo mkdir /sys/fs/cgroup/slow
id=$(stat -c %i /sys/fs/cgroup/slow)
echo "set $id 4000" | sudo tee /proc/time_dilation     # 4 times slower
sudo sh -c 'echo $$ > /sys/fs/cgroup/slow/cgroup.procs
            exec unshare --time -- sh -c "date; sleep 5; date"'   # takes 20 seconds
echo "clear $id" | sudo tee /proc/time_dilation
sudo cat /proc/time_dilation                           # lists what is tagged
```

Two things matter about the order:

- **Tag first, then exec.** A program's clock reads switch over when it execs.
  One that was already running keeps reading real time while its waits are
  already dilated, which is worse than no dilation at all.
- **`unshare --time`** gives the program a time namespace of its own. Clock reads
  then stay as fast as they always are. It works without one too, but every clock
  read becomes a system call.

## Using it with Docker

`time_dilation.launch.gated()` wraps a container's command so that it waits until
the container has been tagged:

```python
from pathlib import Path
from time_dilation import cgroups, launch

gate = Path("/tmp/gate-web")
gate.mkdir()
# docker run -d --name web --cap-add SYS_ADMIN \
#     -v /tmp/gate-web:/run/time-dilation \
#     --entrypoint /bin/sh IMAGE -c "<launch.gated('/usr/bin/my-server')>"

cgroups.set_dilation(cgroups.container_cgroup_id("web"), 4)
launch.open_gate(gate)
```

`DilationController` does the last two steps itself, does them again when a
container restarts, and raises the factor when the simulation falls behind.
`tests/vm/docker_test.py` is a complete example.

## Using the ns-3 module

Link `ns3/` into ns-3's `contrib/` directory and build ns-3 as usual:

```
ln -s "$PWD/ns3" /path/to/ns-3/contrib/dilated-realtime
cd /path/to/ns-3
./ns3 configure --enable-examples --enable-tests
./ns3 build
./test.py --suite=dilated-realtime
```

In a simulation script:

```cpp
Config::SetDefault("ns3::DilatedRealtimeSimulatorImpl::DilationFactor", DoubleValue(4));
GlobalValue::Bind("SimulatorImplementationType",
                  StringValue("ns3::DilatedRealtimeSimulatorImpl"));
```

`ns3/examples/dilated-wifi-taps.cc` is the simulation behind
`examples/wifi_echo.py`:

```
sudo examples/wifi_echo.py --neighbors 2 --factor 20 \
    --ns3 /path/to/ns-3/build/contrib/dilated-realtime/examples/ns3.44-dilated-wifi-taps-default
```

## Limitations

- **Not dilated:** `epoll_pwait2`, `timerfd`, POSIX timers, `setitimer`, `alarm`,
  `io_uring` timeouts, kernel packet timestamps (`SO_TIMESTAMP`), `/proc/uptime`,
  CPU time, and 32-bit programs. A program that relies on one of these mixes real
  and dilated time.
- **Kernel network timers** (TCP retransmission, ARP) run on the real clock.
  `time_dilation.network` stretches the ones that can be stretched.
- **Remaining time** is real, not dilated, where the kernel reports it: after an
  interrupted `nanosleep`, or from `select`. `getsockopt` likewise returns a
  socket timeout that is already scaled.
- **Clear a tag, or unload the module, only after the processes have exited.** One
  that keeps running keeps its slowed-down clock while its waits go by the real
  one, so waiting for a deadline returns at once.
- **A tag covers one cgroup, not the ones below it.** A container that runs its
  own init system needs each of its cgroups tagged.
- **Without a working TSC** the kernel's fast clock path can't be scaled, and every
  clock read becomes a system call.
- **Start the controller from a rough estimate.** Frames that arrived while the
  factor was too low are queued in the simulation's future, and until it gets
  there the controller sees a backlog and keeps raising the factor. Started at 1
  on a loaded network it ends up far higher than needed.

## Tests

| Command | Covers |
|---|---|
| `python3 -m pytest` | The Python package |
| `tests/vm/run.sh` | The kernel module, in a virtual machine |
| `tests/vm/with-host-files.sh ... tests/vm/docker_test.py` | Real containers, in a virtual machine |
| `./test.py --suite=dilated-realtime` in ns-3 | The simulator |

## License

GPL-2.0-only. The simulator is derived from ns-3, which is licensed that way, and
the kernel module uses interfaces that the kernel only offers to GPL modules.

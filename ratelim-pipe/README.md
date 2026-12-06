# /dev/throttled — rate-limited byte pipe

A character device that works like `/dev/null` (write) and `/dev/zero` (read),
but caps throughput with a token bucket refilled by a kernel timer.

| file | what |
|---|---|
| `throttled.c` | kernel module (misc device `/dev/throttled`) |
| `throttled_uapi.h` | ioctl/struct definitions shared with user space |
| `throttlectl.c` | get/set config, stats, live `watch` |
| `thrbench.c` | read/write benchmark that shows throughput and per-call blocking |
| `test.sh` | end-to-end test (needs root to load the module) |

## How it works

* **Two buckets:** reads and writes each get one, both using the same `rate` (B/s),
  `burst` (bucket depth) and `tick_ms`. Both start full.
* **Refill:** a `timer_list` fires every `tick_ms` and adds `rate × elapsed`
  tokens. `elapsed` is the real time since the last refill (ktime), and the
  fraction of a byte left over carries to the next tick, so the long-run rate
  stays exact even though ticks land on jiffy boundaries (10 ms rounds to
  12 ms at HZ=250). The timer stops once both buckets are full, and the next
  call that takes tokens starts it again.
* **Backpressure** follows pipe rules:
  * a blocking `write()` sleeps until the whole buffer has been accepted. If a
    signal arrives after some progress, it returns a short count;
  * a blocking `read()` sleeps until at least one token is available, then
    returns `min(count, tokens)` bytes. With `dd`, use `iflag=fullblock`;
  * with `O_NONBLOCK`, a call returns a short count, or `-EAGAIN` when the
    bucket is empty. `poll()` reports `POLLIN`/`POLLOUT` while the matching
    bucket has tokens.
* `rate=0` means unlimited.
* `burst` must be at least one tick's refill (`rate × tick`). Otherwise the
  effective rate would quietly be capped at `burst/tick`, so the driver
  rejects the setting with `EINVAL`.

## Build / load

```sh
make                                   # module + tools
sudo insmod throttled.ko rate=10240 burst=4096 tick_ms=10   # these are the defaults
```

The data path is open to everyone (mode 0666). Changing the config needs root
(`CAP_SYS_ADMIN` for the ioctl, root-owned sysfs files).

## Use

```sh
dd if=/dev/zero of=/dev/throttled bs=1K count=44          # ~4 s: 4K burst + 40K @ 10K/s
dd if=/dev/throttled of=/dev/null bs=1K count=44 iflag=fullblock
pv -r < /dev/throttled > /dev/null                         # watch ~10 KiB/s

./thrbench -w -b 4K -t 5        # per-second KiB/s + avg/max time blocked per call
./thrbench -r -n -b 64K -t 5    # non-blocking + poll, counts EAGAIN / short reads

sudo ./throttlectl set rate=100K burst=256K tick=5
./throttlectl get | stats | watch [interval] | reset
sudo ./throttlectl refill       # top both buckets up to burst

cat /sys/class/misc/throttled/{rate,burst,tick_ms,fill,stats}
echo 51200 | sudo tee /sys/class/misc/throttled/rate
```

## ioctls (`throttled_uapi.h`)

| ioctl | arg | |
|---|---|---|
| `THROTTLED_IOC_GET_CONFIG` | `struct throttled_config *` | |
| `THROTTLED_IOC_SET_CONFIG` | `struct throttled_config *` | atomic, root |
| `THROTTLED_IOC_GET_STATS` | `struct throttled_stats *` | bytes, calls, throttled, eagain, wait_ns, tokens per direction |
| `THROTTLED_IOC_RESET_STATS` | — | |
| `THROTTLED_IOC_FILL_BUCKETS` | — | root |

## Testing without touching the host kernel

`test.sh` loads and unloads the module itself. To run it in a throwaway VM
that boots the host kernel:

```sh
vng --run /boot/vmlinuz-$(uname -r) --rwdir=$PWD --user root --exec ./test.sh
```

(On this machine vng is installed for Python 3.11, so run it as
`python3.11 /usr/local/bin/vng ...`, with a `virtme-run` shim on `PATH` that
does the same.)

# powerMonitor

`powerMonitor` records the power and the energy of all the NVIDIA GPUs of a node while an application runs. It
is an external process, one per node: the application does not need to be modified.

This is version 2. Version 1 (commit `b0f6c31`) was used for the GPU measurements of:

> M. Bernaschi, A. Celestini, G. Richelli, P. D'Ambra, "On the energy efficiency of sparse matrix computations on
> multi-GPU clusters", *Future Generation Computer Systems* 183 (2026) 108519,
> <https://doi.org/10.1016/j.future.2026.108519>

See [Changes from version 1](#changes-from-version-1).

## How it works

The NVIDIA driver records the power of each GPU in an internal buffer: on the A30 GPUs we use, one sample about
every 20 ms, and the buffer covers only the last ~2.4 s. `powerMonitor` reads the new samples of every GPU at a
fixed interval (default 1000 ms) with `nvmlDeviceGetSamples` and writes them to file at once. At each reading it
also records, for every GPU, the energy counter (`nvmlDeviceGetTotalEnergyConsumption`) and the state of the GPU:
clocks, temperature, P-state, clock event reasons and utilization.

Between two readings it sleeps. It uses NVML only, so it creates no CUDA context on the GPUs. The data are
flushed to file at every reading: there is no limit on the duration, and if `powerMonitor` is killed at most the
last interval is lost.

## Building

It needs a C compiler and the NVML header (`nvml.h`) and stub library of the CUDA toolkit:

```bash
make CUDA_HOME=/path/to/cuda
```

This creates `bin/powerMonitor`. The stub library is used only to link: at run time `powerMonitor` uses the
`libnvidia-ml.so.1` of the driver installed on the node.

## Usage

```
powerMonitor -o <dir> [-p <id>] [-i <ms>] [-- <command> [arguments]]
  -o, --output-dir <dir>   write the files to <dir>; created if it does not exist (its parent must exist)
  -p, --proc-id <id>       write the PID of powerMonitor to <dir>/<id>.pid (removed at the end)
  -i, --interval <ms>      interval between two readings, 10-2000 ms (default 1000)
  -h, --help               this message
  -V, --version            version
```

The interval cannot exceed 2000 ms because the driver buffer covers only ~2.4 s: with a longer interval samples
would be lost. A shorter interval gives the state of the GPUs (clocks, temperature, ...) more often; the power
samples are the same.

### External mode

Without a command, `powerMonitor` runs until it receives `SIGINT` or `SIGTERM`; it then makes a last reading,
writes a summary and exits.

```bash
powerMonitor -o run_dir -p 0 &
./application
kill -INT $(cat run_dir/0.pid)
```

On a cluster, one `powerMonitor` per node, each with its own id. With SLURM, as in the jobs of the paper cited
above:

```bash
# start: one powerMonitor on node i, in the background
srun --nodelist=<node i> --nodes=1 --ntasks=1 --cpus-per-task=1 --overlap powerMonitor -o run_dir -p <i> &
# ... the application ...
# stop: SIGINT to the powerMonitor of node i, found through its PID file
srun --nodelist=<node i> --nodes=1 --ntasks=1 --overlap pkill --signal SIGINT --pidfile run_dir/<i>.pid
```

### Wrapper mode

With a command, `powerMonitor` makes a first reading, starts the command, measures while the command runs, makes a
last reading when it ends, and exits with the exit code of the command (128 + signal number if the command was
killed by a signal, 127 if it could not be executed).

```bash
powerMonitor -o run_dir -- ./application arg1 arg2
```

In wrapper mode `SIGINT` and `SIGTERM` do not stop the measurement: the command receives them too (Ctrl-C in a
terminal, SLURM at the end of the time limit), and the measurement ends when the command ends. To stop the
measurement, stop the command.

## Output files

All in `<dir>`. `<host>` is the node name up to the first dot, so several nodes can write to the same folder.

| File | Content |
|---|---|
| `samples_<host>.csv` | the driver samples, one row per sample |
| `readings_<host>.csv` | one row per GPU at each reading |
| `info_<host>.txt` | configuration and GPUs at the start, a summary at the end |
| `<id>.pid` | PID of `powerMonitor`, only with `-p`; removed at the end |

**`samples_<host>.csv`**

| Column | Content |
|---|---|
| `gpu` | NVML index of the GPU, the same as in `nvidia-smi` |
| `time_us` | time of the sample given by the driver, µs, `CLOCK_REALTIME` |
| `power_mW` | power, mW |

Only the samples taken after the start of `powerMonitor` are written, each one once.

**`readings_<host>.csv`**

| Column | Content |
|---|---|
| `gpu` | NVML index of the GPU |
| `realtime_us`, `monotonic_us` | time of the reading, µs, `CLOCK_REALTIME` and `CLOCK_MONOTONIC` |
| `energy_mJ` | energy counter of the GPU, mJ (energy since the driver was loaded) |
| `new_samples` | samples written for this GPU at this reading |
| `sm_MHz`, `mem_MHz` | clock of the cores and of the memory, MHz |
| `temp_C` | temperature of the GPU, °C |
| `pstate` | performance state: 0-15 for P0-P15, 32 if unknown |
| `clock_reasons` | bit mask of the reasons why the clocks are reduced (`nvmlDeviceGetCurrentClocksEventReasons`); `0x0` means no reduction, several reasons add up (e.g. `0x5` = `0x1` + `0x4`): `0x1` GPU idle, `0x2` application clocks setting, `0x4` software power cap, `0x8` hardware slowdown, `0x10` sync boost, `0x20` software thermal slowdown, `0x40` hardware thermal slowdown, `0x80` hardware power brake slowdown, `0x100` display clock setting |
| `util_pct` | GPU utilization: percentage of time in which a kernel was running, over the driver's last sample period |

A value that NVML could not read is left empty; the errors are counted in the summary.

**`info_<host>.txt`**: version, command line, node, SLURM job, PID, mode, interval, start time, driver and NVML
versions, and for each GPU name, UUID, PCI bus, power limit and persistence mode. At the end: end time, duration,
reason of the stop, CPU time used by `powerMonitor`, and for each GPU the number of samples, the longest interval
between two samples, the highest sample, the energy and the mean power from the energy counter, and the number of
NVML errors.

## Notes

- **What a sample is.** On the A30 GPUs each 20 ms sample is a mean over ~30 ms: peaks shorter than ~50 ms appear
  lower than they are. The energy is conserved: the integral of the samples is correct.
- **Energy counter.** On the A30 GPUs it is updated about every 100 ms: the energy over an interval read from the
  counter has an error of up to ±100 ms × power. For short intervals the integral of the samples is better.
- **Aligning with the application.** The sample times use the system clock of the node (`CLOCK_REALTIME`). If the
  application prints the start and end time of its phases with the same clock (e.g. `clock_gettime(CLOCK_REALTIME)`
  or `std::chrono::system_clock`), the samples of each phase can be selected directly.
- **GPU numbering.** `gpu` is the NVML index, which always refers to the physical GPUs in PCI bus order. CUDA may
  number them differently (`CUDA_VISIBLE_DEVICES`, `CUDA_DEVICE_ORDER`): to match an application process with its
  GPU, use the PCI bus (in `info_<host>.txt`, and from `cudaDeviceGetPCIBusId` in the application).
- **Cost.** At each reading about eight NVML calls per GPU; between readings the process sleeps. The CPU time used
  is in the summary.

## Changes from version 1

Version 1 read the power with `nvmlDeviceGetPowerUsage` in a loop without pauses, kept the samples in memory and
wrote them only at the end. Version 2 is a rewrite, in C:

- **No busy loop.** `sleep(TIME_STEP)` with `TIME_STEP = 0.00001` was `sleep(0)`: one core was busy for the
  whole measurement, and its energy ended up in the CPU energy of the node. Now the process sleeps between readings.
- **Driver samples instead of repeated reads.** `nvmlDeviceGetPowerUsage` changes value only about every 100 ms on
  the A30 GPUs, so almost all the samples of version 1 were repetitions. The driver buffer gives the distinct
  samples, every ~20 ms.
- **Continuous writing.** No limit of 2,000,000 samples per GPU (2-9 minutes), and the data are not lost if the
  process is killed.
- **Absolute times** (µs, `CLOCK_REALTIME`) instead of times relative to the first sample of each GPU, so the
  `startTime_<host>.time` file is no longer needed.
- **Energy counter and GPU state** at each reading, and an info file with the GPUs and a summary.
- **One file for all the GPUs** of a node (`samples_<host>.csv`) instead of one per GPU
  (`nvmlPowerProfile_<gpu>_<host>.csv`).
- **Wrapper mode** (`powerMonitor -o <dir> -- <command>`), stop also on `SIGTERM`, optional `-p`, adjustable
  interval, no limit on the number of GPUs.
- **External use only.** The functions to embed the monitor in an application (`gPower.h`) are gone.
- **Bugs fixed:** the start time was passed to the sampling thread as a pointer to a local variable; the total
  used for the mean power was not initialized; a `std::string` was printed with `%s`; the files were written
  inside the signal handler; on an NVML error at start the program waited for a key; without `-p` it crashed.

The command line (`-o`, `-p`, stop with `SIGINT`) is the same as in version 1, so the job scripts used for the
paper cited above start and stop version 2 unchanged. The output files are different.

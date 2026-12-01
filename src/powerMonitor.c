// powerMonitor 2: power and energy of all the NVIDIA GPUs of a node, read from the driver's power sample buffer.
// 2025-2026 Istituto per le Applicazioni del Calcolo "Mauro Picone"
// alessandro.celestini@cnr.it
//
// The driver records the power of each GPU about every 20 ms in an internal buffer that covers only ~2.4 s.
// powerMonitor reads the new samples of every GPU at a fixed interval (default 1000 ms) with nvmlDeviceGetSamples
// and writes them to file at once. At each reading it also records, for every GPU, the energy counter and the
// state of the GPU (clocks, temperature, P-state, clock event reasons, utilization). Between two readings it
// sleeps: no busy loop, no limit on the duration, and if it is killed at most the last interval is lost.
// It uses NVML only: no CUDA context is created.
//
// Two ways to run it (details in README.md):
//   external:  powerMonitor -o <dir> [-p <id>] [-i <ms>] &
//              it runs until it receives SIGINT or SIGTERM, then makes a last reading and exits
//   wrapper:   powerMonitor -o <dir> [-p <id>] [-i <ms>] -- <command> [arguments]
//              it measures while the command runs and exits with the exit code of the command
//
// Files written in <dir>, where <host> is the node name up to the first dot:
//   samples_<host>.csv    one row per driver sample:          gpu,time_us,power_mW
//   readings_<host>.csv   one row per GPU at each reading:    gpu,realtime_us,monotonic_us,energy_mJ,new_samples,
//                                                             sm_MHz,mem_MHz,temp_C,pstate,clock_reasons,util_pct
//   info_<host>.txt       configuration and GPUs at the start, a summary at the end
//   <id>.pid              PID of powerMonitor, only with -p; removed at the end
// Times are in µs: time_us and realtime_us from CLOCK_REALTIME (the clock of the sample timestamps), monotonic_us
// from CLOCK_MONOTONIC. <gpu> is the NVML index, the same as in nvidia-smi. A value that NVML could not read is
// left empty.
//
// Build: make (see Makefile).

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <nvml.h>

#define PM_VERSION "2.0.0"
#define MIN_INTERVAL_MS 10
#define MAX_INTERVAL_MS 2000     // the driver buffer covers only ~2.4 s: with a longer interval samples are lost
#define MAX_ERRORS_PRINTED 5     // NVML errors printed per GPU; the further ones are only counted
#define TEXT_LEN 96              // buffers for GPU name, UUID, driver and NVML versions (NVML needs at most 96)

// NVML renamed the "clocks throttle reasons" to "clocks event reasons" in CUDA 12.2 (driver 535): with an older
// nvml.h, which does not define the new names, the old function is used (same value)
#ifdef nvmlClocksEventReasonGpuIdle
#define GET_CLOCK_REASONS nvmlDeviceGetCurrentClocksEventReasons
#else
#define GET_CLOCK_REASONS nvmlDeviceGetCurrentClocksThrottleReasons
#endif

#define USAGE                                                                                                     \
    "Usage: %s -o <dir> [-p <id>] [-i <ms>] [-- <command> [arguments]]\n"                                       \
    "  -o, --output-dir <dir>   write the files to <dir>; created if it does not exist (its parent must exist)\n" \
    "  -p, --proc-id <id>       write the PID of powerMonitor to <dir>/<id>.pid (removed at the end)\n"           \
    "  -i, --interval <ms>      interval between two readings, %d-%d ms (default 1000)\n"                       \
    "  -h, --help               this message\n"                                                                  \
    "  -V, --version            version\n"                                                                       \
    "Without a command, powerMonitor runs until SIGINT or SIGTERM. With a command, it measures while the\n"      \
    "command runs and exits with its exit code.\n"

// --- State of each GPU ------------------------------------------------------------------------------------------
typedef struct {
    nvmlDevice_t dev;
    unsigned long long last_us;          // time of the newest sample already written: only newer ones are written
    unsigned long long n_samples;        // samples written
    unsigned long long max_gap_us;       // longest interval between two consecutive samples written
    unsigned long long max_gap_end_us;   // time of the sample that closes that interval
    double max_power_mW;                 // highest sample written
    unsigned long long e_first_mJ, e_last_mJ;   // energy counter at the first and at the last good reading
    unsigned long long t_first_us, t_last_us;   // realtime of those two readings
    int have_energy;                     // 1 after the first good reading of the energy counter
    unsigned long errors;                // NVML errors on this GPU
} Gpu;

static Gpu *gpus = NULL;
static unsigned ngpu = 0;
static nvmlSample_t *buf = NULL;         // buffer for nvmlDeviceGetSamples, enlarged when needed
static unsigned buf_len = 0;

// --- Signals: the handlers only set a flag, the main loop does the work -----------------------------------------
static volatile sig_atomic_t stop_signal = 0;   // number of the last SIGINT or SIGTERM received, 0 if none
static volatile sig_atomic_t child_event = 0;   // 1 when the command (wrapper mode) may have ended

static void on_stop(int sig) { stop_signal = sig; }
static void on_child(int sig) { (void)sig; child_event = 1; }

// Time in µs from the given clock
static unsigned long long time_us(clockid_t clock_id)
{
    struct timespec t;
    clock_gettime(clock_id, &t);
    return (unsigned long long)t.tv_sec * 1000000ULL + (unsigned long long)t.tv_nsec / 1000ULL;
}

// CLOCK_REALTIME time in µs as local time "YYYY-MM-DDThh:mm:ss.mmm+hhmm"
static void iso_time(unsigned long long us, char *out, size_t len)
{
    time_t sec = (time_t)(us / 1000000ULL);
    struct tm tm;
    char date[32], zone[8];
    localtime_r(&sec, &tm);
    strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &tm);
    strftime(zone, sizeof(zone), "%z", &tm);
    snprintf(out, len, "%s.%03llu%s", date, (us / 1000ULL) % 1000ULL, zone);
}

// Counts an NVML error of GPU g and prints the first MAX_ERRORS_PRINTED ones
static void nvml_error(unsigned g, const char *what, nvmlReturn_t r)
{
    gpus[g].errors++;
    if (gpus[g].errors <= MAX_ERRORS_PRINTED)
        fprintf(stderr, "powerMonitor: GPU %u: %s: %s%s\n", g, what, nvmlErrorString(r),
                gpus[g].errors == MAX_ERRORS_PRINTED ? " (further errors on this GPU are only counted)" : "");
}

// Value of an NVML sample as a number, whatever type the driver declares
static double sample_value(nvmlValueType_t type, nvmlValue_t v)
{
    switch (type) {
    case NVML_VALUE_TYPE_DOUBLE:             return v.dVal;
    case NVML_VALUE_TYPE_UNSIGNED_INT:       return (double)v.uiVal;
    case NVML_VALUE_TYPE_UNSIGNED_LONG:      return (double)v.ulVal;
    case NVML_VALUE_TYPE_UNSIGNED_LONG_LONG: return (double)v.ullVal;
    default:                                 return (double)v.ullVal;
    }
}

// Writes the power samples of GPU g newer than the last one written and returns how many there are.
// As in the NVML documentation: first ask how many samples there are (samples = NULL), then read them.
static unsigned read_samples(FILE *f, unsigned g)
{
    Gpu *p = &gpus[g];
    nvmlValueType_t type;
    unsigned int n = 0;

    // --- 1. How many samples: with a NULL buffer NVML only writes their number in n
    nvmlReturn_t r = nvmlDeviceGetSamples(p->dev, NVML_TOTAL_POWER_SAMPLES, p->last_us, &type, &n, NULL);
    if (r == NVML_ERROR_NOT_FOUND || (r == NVML_SUCCESS && n == 0))
        return 0;                                            // no new samples
    if (r != NVML_SUCCESS && r != NVML_ERROR_INSUFFICIENT_SIZE) {
        nvml_error(g, "nvmlDeviceGetSamples (count)", r);
        return 0;
    }
    // --- 2. Buffer large enough for n samples
    if (n > buf_len) {
        nvmlSample_t *b = realloc(buf, n * sizeof(nvmlSample_t));
        if (b == NULL) {
            fprintf(stderr, "powerMonitor: GPU %u: not enough memory for %u samples\n", g, n);
            return 0;
        }
        buf = b;
        buf_len = n;
    }
    // --- 3. Read the samples (n now says how many NVML has actually copied)
    r = nvmlDeviceGetSamples(p->dev, NVML_TOTAL_POWER_SAMPLES, p->last_us, &type, &n, buf);
    if (r == NVML_ERROR_NOT_FOUND)
        return 0;
    if (r != NVML_SUCCESS) {
        nvml_error(g, "nvmlDeviceGetSamples", r);
        return 0;
    }
    // --- 4. Write the new ones, keeping the time of the newest and the longest interval between two of them
    unsigned long long previous = p->last_us;   // samples not newer than this have already been written
    unsigned n_new = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned long long t = buf[i].timeStamp;
        if (t <= previous)
            continue;
        double mW = sample_value(type, buf[i].sampleValue);
        fprintf(f, "%u,%llu,%.0f\n", g, t, mW);
        if (p->n_samples > 0 && t > p->last_us && t - p->last_us > p->max_gap_us) {
            p->max_gap_us = t - p->last_us;
            p->max_gap_end_us = t;
        }
        if (t > p->last_us)
            p->last_us = t;
        if (mW > p->max_power_mW)
            p->max_power_mW = mW;
        p->n_samples++;
        n_new++;
    }
    return n_new;
}

// One reading of all the GPUs: energy counter and state in readings, new power samples in samples
static void take_reading(FILE *fs, FILE *fr)
{
    for (unsigned g = 0; g < ngpu; g++) {
        Gpu *p = &gpus[g];
        // Strings, so that a value NVML could not read stays empty in the file
        char energy[24] = "", sm[12] = "", mem[12] = "", temp[12] = "", pstate[12] = "", reasons[24] = "",
             util[12] = "";
        unsigned long long e, ull;
        unsigned int v;
        nvmlPstates_t ps;
        nvmlUtilization_t u;
        nvmlReturn_t r;

        // The energy counter is read right after the two clocks, so that rt and mono are its time
        unsigned long long rt = time_us(CLOCK_REALTIME);
        unsigned long long mono = time_us(CLOCK_MONOTONIC);
        if ((r = nvmlDeviceGetTotalEnergyConsumption(p->dev, &e)) == NVML_SUCCESS) {
            snprintf(energy, sizeof(energy), "%llu", e);
            if (!p->have_energy) {
                p->e_first_mJ = e;
                p->t_first_us = rt;
                p->have_energy = 1;
            }
            p->e_last_mJ = e;
            p->t_last_us = rt;
        } else
            nvml_error(g, "nvmlDeviceGetTotalEnergyConsumption", r);

        // State of the GPU
        if ((r = nvmlDeviceGetClockInfo(p->dev, NVML_CLOCK_SM, &v)) == NVML_SUCCESS)
            snprintf(sm, sizeof(sm), "%u", v);
        else
            nvml_error(g, "nvmlDeviceGetClockInfo (SM)", r);
        if ((r = nvmlDeviceGetClockInfo(p->dev, NVML_CLOCK_MEM, &v)) == NVML_SUCCESS)
            snprintf(mem, sizeof(mem), "%u", v);
        else
            nvml_error(g, "nvmlDeviceGetClockInfo (memory)", r);
        if ((r = nvmlDeviceGetTemperature(p->dev, NVML_TEMPERATURE_GPU, &v)) == NVML_SUCCESS)
            snprintf(temp, sizeof(temp), "%u", v);
        else
            nvml_error(g, "nvmlDeviceGetTemperature", r);
        if ((r = nvmlDeviceGetPerformanceState(p->dev, &ps)) == NVML_SUCCESS)
            snprintf(pstate, sizeof(pstate), "%d", (int)ps);         // 0-15 for P0-P15, 32 if unknown
        else
            nvml_error(g, "nvmlDeviceGetPerformanceState", r);
        if ((r = GET_CLOCK_REASONS(p->dev, &ull)) == NVML_SUCCESS)
            snprintf(reasons, sizeof(reasons), "0x%llx", ull);       // bit mask, see README.md
        else
            nvml_error(g, "nvmlDeviceGetCurrentClocksEventReasons", r);
        if ((r = nvmlDeviceGetUtilizationRates(p->dev, &u)) == NVML_SUCCESS)
            snprintf(util, sizeof(util), "%u", u.gpu);
        else
            nvml_error(g, "nvmlDeviceGetUtilizationRates", r);

        // New power samples, then the reading row with their number
        unsigned n_new = read_samples(fs, g);
        fprintf(fr, "%u,%llu,%llu,%s,%u,%s,%s,%s,%s,%s,%s\n", g, rt, mono, energy, n_new, sm, mem, temp, pstate,
                reasons, util);
    }
    fflush(fs);              // the data stay in the files even if powerMonitor is killed
    fflush(fr);
}

// Sleeps until t_us on CLOCK_MONOTONIC; returns earlier if a signal sets one of the two flags (clock_nanosleep is
// interrupted by a signal even with SA_RESTART)
static void sleep_until(unsigned long long t_us)
{
    struct timespec ts = { (time_t)(t_us / 1000000ULL), (long)(t_us % 1000000ULL) * 1000L };
    while (!stop_signal && !child_event) {
        int r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        if (r != EINTR)
            break;                                           // deadline reached (or error)
    }
}

// Summary of the measurement, at the end, to the info file and to stderr
static void write_summary(FILE *out, unsigned long long t0_us, unsigned long long t1_us, const char *stop)
{
    char when[48];
    struct rusage ru;
    iso_time(t1_us, when, sizeof(when));
    getrusage(RUSAGE_SELF, &ru);
    fprintf(out, "end: %s (realtime_us %llu)\n", when, t1_us);
    fprintf(out, "duration_s: %.3f\n", (t1_us - t0_us) / 1e6);
    fprintf(out, "stop: %s\n", stop);
    fprintf(out, "cpu_time_s: user %.3f, system %.3f\n", ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6,
            ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6);
    for (unsigned g = 0; g < ngpu; g++) {
        Gpu *p = &gpus[g];
        fprintf(out, "gpu %u: samples %llu, max_gap_ms %.1f", g, p->n_samples, p->max_gap_us / 1e3);
        if (p->max_gap_us > 0)
            fprintf(out, " (ending at time_us %llu)", p->max_gap_end_us);
        fprintf(out, ", max_power_W %.1f", p->max_power_mW / 1e3);
        if (p->have_energy && p->t_last_us > p->t_first_us)
            fprintf(out, ", energy_J %.3f, mean_power_W %.2f", (p->e_last_mJ - p->e_first_mJ) / 1e3,
                    (p->e_last_mJ - p->e_first_mJ) / 1e3 / ((p->t_last_us - p->t_first_us) / 1e6));
        fprintf(out, ", nvml_errors %lu\n", p->errors);
    }
}

// Opens <dir>/<name>_<host>.<ext> for writing
static FILE *open_output(const char *dir, const char *name, const char *host, const char *ext)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s_%s.%s", dir, name, host, ext);
    FILE *f = fopen(path, "w");
    if (f == NULL)
        fprintf(stderr, "powerMonitor: cannot open %s: %s\n", path, strerror(errno));
    return f;
}

// Called when the start fails. In wrapper mode the command has not been executed yet: closing the pipe makes it
// exit with code 126 without running
static int start_failed(int go_fd, pid_t child, const char *pid_path)
{
    if (go_fd >= 0)
        close(go_fd);
    if (child > 0)
        waitpid(child, NULL, 0);
    if (pid_path[0] != '\0')
        unlink(pid_path);
    return 1;
}

int main(int argc, char **argv)
{
    // --- Options. "+" stops at the first argument that is not an option: what follows is the command
    const char *out_dir = NULL, *proc_id = NULL;
    long interval_ms = 1000;
    static struct option long_options[] = {
        { "output-dir", required_argument, NULL, 'o' },
        { "proc-id",    required_argument, NULL, 'p' },
        { "interval",   required_argument, NULL, 'i' },
        { "help",       no_argument,       NULL, 'h' },
        { "version",    no_argument,       NULL, 'V' },
        { NULL, 0, NULL, 0 }
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "+o:p:i:hV", long_options, NULL)) != -1) {
        switch (opt) {
        case 'o': out_dir = optarg; break;
        case 'p': proc_id = optarg; break;
        case 'i': interval_ms = atol(optarg); break;
        case 'V': printf("powerMonitor %s\n", PM_VERSION); return 0;
        case 'h': printf(USAGE, argv[0], MIN_INTERVAL_MS, MAX_INTERVAL_MS); return 0;
        default:  fprintf(stderr, USAGE, argv[0], MIN_INTERVAL_MS, MAX_INTERVAL_MS); return 1;
        }
    }
    if (out_dir == NULL) {
        fprintf(stderr, USAGE, argv[0], MIN_INTERVAL_MS, MAX_INTERVAL_MS);
        return 1;
    }
    if (interval_ms < MIN_INTERVAL_MS || interval_ms > MAX_INTERVAL_MS) {
        fprintf(stderr, "powerMonitor: the interval must be between %d and %d ms: the driver buffer covers only "
                "~2.4 s\n", MIN_INTERVAL_MS, MAX_INTERVAL_MS);
        return 1;
    }
    if (proc_id != NULL && (proc_id[0] == '\0' || strchr(proc_id, '/') != NULL)) {
        fprintf(stderr, "powerMonitor: the id given with -p must not be empty or contain '/'\n");
        return 1;
    }
    char **cmd = optind < argc ? &argv[optind] : NULL;   // the command, in wrapper mode

    // --- Node name, up to the first dot
    char host[256] = "";
    gethostname(host, sizeof(host) - 1);
    host[strcspn(host, ".")] = '\0';

    // --- Wrapper mode: the command is started now, before NVML and the output files are opened, so that it does
    //     not inherit their descriptors. It waits on a pipe and is executed only after the first reading.
    pid_t child = -1;
    int go_fd = -1;
    if (cmd != NULL) {
        int fds[2];
        if (pipe(fds) != 0) {
            perror("powerMonitor: pipe");
            return 1;
        }
        child = fork();
        if (child < 0) {
            perror("powerMonitor: fork");
            return 1;
        }
        if (child == 0) {                                // the process that becomes the command
            char c;
            ssize_t k;
            close(fds[1]);
            do
                k = read(fds[0], &c, 1);
            while (k < 0 && errno == EINTR);
            if (k != 1)
                _exit(126);                              // powerMonitor did not start: the command is not run
            close(fds[0]);
            execvp(cmd[0], cmd);
            fprintf(stderr, "powerMonitor: cannot execute %s: %s\n", cmd[0], strerror(errno));
            _exit(127);
        }
        close(fds[0]);
        go_fd = fds[1];
    }

    // --- Output folder, PID file and output files
    char pid_path[4096] = "";
    if (mkdir(out_dir, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "powerMonitor: cannot create %s: %s\n", out_dir, strerror(errno));
        return start_failed(go_fd, child, pid_path);
    }
    if (proc_id != NULL) {
        snprintf(pid_path, sizeof(pid_path), "%s/%s.pid", out_dir, proc_id);
        FILE *fp = fopen(pid_path, "w");
        if (fp == NULL) {
            fprintf(stderr, "powerMonitor: cannot write %s: %s\n", pid_path, strerror(errno));
            pid_path[0] = '\0';
            return start_failed(go_fd, child, pid_path);
        }
        fprintf(fp, "%d\n", (int)getpid());
        fclose(fp);
    }
    FILE *fs = open_output(out_dir, "samples", host, "csv");
    FILE *fr = open_output(out_dir, "readings", host, "csv");
    FILE *fi = open_output(out_dir, "info", host, "txt");
    if (fs == NULL || fr == NULL || fi == NULL)
        return start_failed(go_fd, child, pid_path);

    // --- Signals. In wrapper mode SIGINT and SIGTERM do not stop the measurement: the command receives them too
    //     (Ctrl-C, SLURM) and the measurement ends when the command ends.
    //     SA_RESTART: a system call interrupted by one of these signals (inside NVML, or a write) is resumed instead
    //     of failing. clock_nanosleep is interrupted anyway, so a signal still ends the wait at once.
    //     They are installed after the fork: the command keeps the default behavior of all signals.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    // SIGPIPE ignored: a write to a pipe with no reader (the start byte for a command that has already died, or a
    // closed stderr) then fails with an error instead of terminating powerMonitor
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    if (child > 0) {
        sa.sa_handler = on_child;
        sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;         // only when the command ends, not when it is stopped
        sigaction(SIGCHLD, &sa, NULL);
    }

    // --- NVML: connect to the driver, one handle per GPU
    nvmlReturn_t r = nvmlInit();
    if (r != NVML_SUCCESS) {
        fprintf(stderr, "powerMonitor: nvmlInit: %s\n", nvmlErrorString(r));
        return start_failed(go_fd, child, pid_path);
    }
    if ((r = nvmlDeviceGetCount(&ngpu)) != NVML_SUCCESS || ngpu == 0) {
        fprintf(stderr, "powerMonitor: no GPUs (%s)\n", r == NVML_SUCCESS ? "count 0" : nvmlErrorString(r));
        nvmlShutdown();
        return start_failed(go_fd, child, pid_path);
    }
    gpus = calloc(ngpu, sizeof(Gpu));
    if (gpus == NULL) {
        fprintf(stderr, "powerMonitor: not enough memory\n");
        nvmlShutdown();
        return start_failed(go_fd, child, pid_path);
    }
    for (unsigned g = 0; g < ngpu; g++) {
        if ((r = nvmlDeviceGetHandleByIndex(g, &gpus[g].dev)) != NVML_SUCCESS) {
            fprintf(stderr, "powerMonitor: GPU %u: nvmlDeviceGetHandleByIndex: %s\n", g, nvmlErrorString(r));
            nvmlShutdown();
            return start_failed(go_fd, child, pid_path);
        }
    }

    // --- Info file: configuration and GPUs. Only the samples taken after t0 are written: without this limit the
    //     first reading would also write the ~2.4 s of samples already in the driver buffer
    unsigned long long t0 = time_us(CLOCK_REALTIME);
    char when[48], text[TEXT_LEN];
    iso_time(t0, when, sizeof(when));
    fprintf(fi, "powerMonitor %s\ncommand:", PM_VERSION);
    for (int a = 0; a < argc; a++)
        fprintf(fi, " %s", argv[a]);
    fprintf(fi, "\nhost: %s\nslurm_job: %s\npid: %d\nmode: %s\ninterval_ms: %ld\nstart: %s (realtime_us %llu)\n",
            host, getenv("SLURM_JOB_ID") ? getenv("SLURM_JOB_ID") : "none", (int)getpid(),
            child > 0 ? "wrapper" : "external", interval_ms, when, t0);
    if (nvmlSystemGetDriverVersion(text, sizeof(text)) == NVML_SUCCESS)
        fprintf(fi, "driver: %s\n", text);
    if (nvmlSystemGetNVMLVersion(text, sizeof(text)) == NVML_SUCCESS)
        fprintf(fi, "nvml: %s\n", text);
    fprintf(fi, "gpus: %u\n", ngpu);
    for (unsigned g = 0; g < ngpu; g++) {
        char name[TEXT_LEN] = "?", uuid[TEXT_LEN] = "?";
        nvmlPciInfo_t pci;
        unsigned int limit_mW = 0;
        nvmlEnableState_t persistence = NVML_FEATURE_DISABLED;
        memset(&pci, 0, sizeof(pci));
        nvmlDeviceGetName(gpus[g].dev, name, sizeof(name));
        nvmlDeviceGetUUID(gpus[g].dev, uuid, sizeof(uuid));
        nvmlDeviceGetPciInfo(gpus[g].dev, &pci);
        nvmlDeviceGetPowerManagementLimit(gpus[g].dev, &limit_mW);
        nvmlDeviceGetPersistenceMode(gpus[g].dev, &persistence);
        fprintf(fi, "gpu %u: %s, uuid %s, pci_bus %s, power_limit_W %.1f, persistence %s\n", g, name, uuid,
                pci.busId, limit_mW / 1e3, persistence == NVML_FEATURE_ENABLED ? "enabled" : "disabled");
        gpus[g].last_us = t0;
    }
    fflush(fi);
    fprintf(fs, "gpu,time_us,power_mW\n");
    fprintf(fr, "gpu,realtime_us,monotonic_us,energy_mJ,new_samples,sm_MHz,mem_MHz,temp_C,pstate,clock_reasons,"
            "util_pct\n");
    fprintf(stderr, "powerMonitor %s: %u GPUs, a reading every %ld ms, files in %s\n", PM_VERSION, ngpu,
            interval_ms, out_dir);

    // --- First reading, then the command can start
    take_reading(fs, fr);
    if (go_fd >= 0) {
        if (write(go_fd, "g", 1) != 1)
            perror("powerMonitor: starting the command");
        close(go_fd);
    }

    // --- Main loop: a reading every interval_ms, on a fixed schedule of the monotonic clock. It ends after the
    //     reading that follows the stop signal (external mode) or the end of the command (wrapper mode)
    int child_done = 0, status = 0;
    unsigned long long interval = (unsigned long long)interval_ms * 1000ULL;
    unsigned long long next = time_us(CLOCK_MONOTONIC);
    for (;;) {
        // Deadline of the next reading; if it has already passed (powerMonitor was suspended), start again from now
        next += interval;
        unsigned long long now = time_us(CLOCK_MONOTONIC);
        if (next <= now)
            next = now + interval;
        sleep_until(next);

        int last_round;
        if (child > 0) {
            if (stop_signal) {
                fprintf(stderr, "powerMonitor: %s received, waiting for the command to end\n",
                        stop_signal == SIGINT ? "SIGINT" : "SIGTERM");
                stop_signal = 0;
            }
            child_event = 0;
            if (!child_done && waitpid(child, &status, WNOHANG) == child)
                child_done = 1;
            last_round = child_done;
        } else
            last_round = stop_signal != 0;
        take_reading(fs, fr);
        if (last_round)
            break;
    }

    // --- Summary, files closed, PID file removed; exit code of the command in wrapper mode
    unsigned long long t1 = time_us(CLOCK_REALTIME);
    char stop[64];
    int code = 0;
    if (child > 0) {
        if (WIFEXITED(status)) {
            code = WEXITSTATUS(status);
            snprintf(stop, sizeof(stop), "command exited with code %d", code);
        } else if (WIFSIGNALED(status)) {
            code = 128 + WTERMSIG(status);
            snprintf(stop, sizeof(stop), "command killed by signal %d", WTERMSIG(status));
        } else
            snprintf(stop, sizeof(stop), "command ended");
    } else
        snprintf(stop, sizeof(stop), "%s", stop_signal == SIGINT ? "SIGINT" : "SIGTERM");
    write_summary(fi, t0, t1, stop);
    write_summary(stderr, t0, t1, stop);
    if (ferror(fs) || ferror(fr) || ferror(fi))
        fprintf(stderr, "powerMonitor: error writing the files in %s: the data may be incomplete\n", out_dir);
    fclose(fs);
    fclose(fr);
    fclose(fi);
    nvmlShutdown();
    if (pid_path[0] != '\0')
        unlink(pid_path);
    free(buf);
    free(gpus);
    return code;
}

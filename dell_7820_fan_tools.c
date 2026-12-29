#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
 
#define I8K_SET_FAN      _IOWR('i', 0x87, size_t)
#define I8K_GET_SPEED    _IOWR('i', 0x85, size_t)
#define I8K_GET_FAN      _IOWR('i', 0x86, size_t)
#define I8K_FAN_CPU_0	 0
#define I8K_FAN_CPU_1	 1
#define I8K_FAN_SYS_0    2
#define I8K_FAN_SYS_1    3
#define I8K_FAN_SYS_2    4
#define I8K_FAN_REAR_0   5
#define I8K_FAN_REAR_1   6

#define I8K_PROC         "/proc/i8k"

/* Driver fan levels. The driver itself calls 0 "off" and 1 "low". */
#define I8K_FAN_LOW      0
#define I8K_FAN_MEDIUM   1
#define I8K_FAN_HIGH     2
#define I8K_FAN_BIOS     3   /* BIOS controls the fan; needs the driver option fan_max=3 */

/* auto mode: each rule (CPU, GPU) uses profile "above" once the temperature has
 * stayed at or above one value for a while, and profile "below" at or below
 * another. In between nothing changes, so the fans do not keep switching. */
#define CONFIG_NAME      "dell-7820-fans.yaml"
#define CONFIG_PATH      "/etc/" CONFIG_NAME
#define LOCK_PATH        "/run/dell-7820-fans.lock"
#define STATE_PATH       "/run/dell-7820-fans.state"  /* last level set, one digit per fan */
#define SET_TRIES        3   /* times to set a fan until the driver confirms it */
#define SET_WAIT_US      1000000  /* wait before reading a fan level back */
#define LOAD_FIRST_US    500000   /* time to measure the first CPU load of watch */
#define AUTO_INTERVAL    5   /* seconds between temperature checks, also for watch */
#define AUTO_RESEND      6   /* after a failure, try again every N checks */

/* Fans that can be set, one bit per fan id. ALL leaves out the CPU fans on
 * purpose, so that "all low" cannot stop them. */
#define FAN(id)          (1 << (id))
#define GROUP_CPU        (FAN(I8K_FAN_CPU_0) | FAN(I8K_FAN_CPU_1))
#define GROUP_SYS0       FAN(I8K_FAN_SYS_0)     /* intake for the PCIe cards */
#define GROUP_SYS1       FAN(I8K_FAN_SYS_1)     /* sys1, sys2: intake for the CPUs */
#define GROUP_SYS2       FAN(I8K_FAN_SYS_2)
#define GROUP_SYS        (GROUP_SYS0 | GROUP_SYS1 | GROUP_SYS2)
#define GROUP_REAR       (FAN(I8K_FAN_REAR_0) | FAN(I8K_FAN_REAR_1))
#define GROUP_ALL        (GROUP_REAR | GROUP_SYS)

#define MAX_CPUS         8
#define MAX_THREADS      1024

static int i8k_fd;
static volatile sig_atomic_t stop;

/* Names by fan id. */
static const char *const fan_names[] = { "cpu0", "cpu1", "sys0", "sys1", "sys2", "rear0", "rear1" };
#define FANS ((int)(sizeof(fan_names) / sizeof(fan_names[0])))

int
i8k_get_fan_speed(int fan)
{
    int args[1];
    int rc;

    args[0] = fan;
    if ((rc=ioctl(i8k_fd, I8K_GET_SPEED, &args)) < 0) {
	return rc;
    }

    return args[0];
}

/* Level the driver reports for a fan, or negative on error. */
static int
i8k_get_fan_level(int fan)
{
    int args[2] = { fan, 0 };

    return ioctl(i8k_fd, I8K_GET_FAN, &args) < 0 ? -1 : args[0];
}

static const char *const level_names[] = { "low", "medium", "high", "bios" };
#define LEVELS ((int)(sizeof(level_names) / sizeof(level_names[0])))

/* Remember the level set for a fan. Only the display uses it, so a failure
 * does not matter. */
static void
save_level(int fan, int level)
{
    int fd = open(STATE_PATH, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    char c = (char)('0' + level);

    if (fd < 0) {
        return;
    }
    if (pwrite(fd, &c, 1, fan) != 1) {
        unlink(STATE_PATH);
    }
    close(fd);
}

/* Level last set for a fan since boot, or -1 if unknown. */
static int
saved_level(int fan)
{
    int fd = open(STATE_PATH, O_RDONLY | O_CLOEXEC);
    char c = 0;
    int ok;

    if (fd < 0) {
        return -1;
    }
    ok = pread(fd, &c, 1, fan) == 1 && c >= '0' && c < '0' + LEVELS;
    close(fd);
    return ok ? c - '0' : -1;
}

int
fan_speed()
{
    int rc = 0;

    for (int i = 0; i < FANS; i++) {
        int speed = i8k_get_fan_speed(i);
        int level;

        if (speed < 0) {
            fprintf(stderr, "Cannot read fan %s: %s\n", fan_names[i], strerror(errno));
            rc = -1;
        }
        level = i8k_get_fan_level(i);
        /* The BIOS moves fans from bios to medium while others are on high. */
        printf("%s:%d (%s%s)\n", fan_names[i], speed,
               level != I8K_FAN_BIOS && saved_level(i) == I8K_FAN_BIOS
                   ? "set to bios, reports " : "",
               level >= 0 && level < LEVELS ? level_names[level] : "unknown level");
    }
    return rc;
}

int
i8k_set_fan_by_id(int fan, int speed)
{
    int args[2];
    int rc;

    args[0] = fan;
    args[1] = speed;
    if ((rc=ioctl(i8k_fd, I8K_SET_FAN, &args)) < 0) {
	return rc;
    }

    return args[0];
}

/* One temperature rule: settings, then its state while auto runs. */
struct rule {
    const char *name;
    int enabled;
    int group;
    int above;              /* Celsius */
    int above_profile;
    int above_delay;        /* seconds at or above before switching */
    int below;
    int below_profile;

    int temp;               /* -1 if unreadable */
    int hot;                /* using above_profile */
    int hot_checks;         /* checks in a row at or above */
};

struct config {
    struct rule cpu;
    struct rule gpu;
    int gpu_index;
    int keep_bios;          /* fans auto leaves to the BIOS if no rule covers them */
};

static const char *
group_name(int group)
{
    static char name[32];
    int sys = group & GROUP_SYS;

    snprintf(name, sizeof(name), "%s%s%s%s%s%s",
             group & GROUP_CPU ? "+cpu" : "",
             sys == GROUP_SYS ? "+sys" : "",
             sys != GROUP_SYS && (sys & GROUP_SYS0) ? "+sys0" : "",
             sys != GROUP_SYS && (sys & GROUP_SYS1) ? "+sys1" : "",
             sys != GROUP_SYS && (sys & GROUP_SYS2) ? "+sys2" : "",
             group & GROUP_REAR ? "+rear" : "");
    return name + 1;
}

/* Group for a name, or 0 if there is none. */
static int
parse_group(const char *arg)
{
    if (strcmp(arg, "rear") == 0) return GROUP_REAR;
    if (strcmp(arg, "sys") == 0)  return GROUP_SYS;
    if (strcmp(arg, "sys0") == 0) return GROUP_SYS0;
    if (strcmp(arg, "sys1") == 0) return GROUP_SYS1;
    if (strcmp(arg, "sys2") == 0) return GROUP_SYS2;
    if (strcmp(arg, "cpu") == 0)  return GROUP_CPU;
    if (strcmp(arg, "all") == 0)  return GROUP_ALL;
    return 0;
}

/* Fans for a comma-separated list of names, or 0 if any of them is wrong. */
static int
parse_groups(const char *arg)
{
    int groups = 0;

    for (;;) {
        size_t len = strcspn(arg, ",");
        char name[8];
        int group;

        if (len >= sizeof(name)) {
            return 0;
        }
        memcpy(name, arg, len);
        name[len] = '\0';
        group = parse_group(name);
        if (!group) {
            return 0;
        }
        groups |= group;
        if (!arg[len]) {
            return groups;
        }
        arg += len + 1;
    }
}

/* Set every fan in the group, then read the levels back and set again those that
 * did not change. Tries them all even if one fails. */
int
i8k_set_fan(int group, int speed)
{
    int error[FANS] = { 0 };   /* errno of the last try */
    int now[FANS];             /* level read back */
    int wrong = 0;

    for (int try = 1; try <= SET_TRIES; try++) {
        for (int i = 0; i < FANS; i++) {
            if ((group & FAN(i)) && (try == 1 || now[i] != speed)) {
                error[i] = i8k_set_fan_by_id(i, speed) < 0 ? errno : 0;
            }
        }
        usleep(SET_WAIT_US);
        /* Check all of them each time: setting one fan can change another. */
        wrong = 0;
        for (int i = 0; i < FANS; i++) {
            if (group & FAN(i)) {
                now[i] = i8k_get_fan_level(i);
                wrong += now[i] != speed;
            }
        }
        if (!wrong) {
            break;
        }
    }

    for (int i = 0; i < FANS; i++) {
        if (!(group & FAN(i))) {
            continue;
        }
        if (now[i] == speed) {
            save_level(i, speed);
        } else if (error[i]) {
            fprintf(stderr, "Cannot set fan %s: %s\n", fan_names[i], strerror(error[i]));
        } else {
            fprintf(stderr, "Fan %s is not on %s after %d tries: the driver reports %s\n",
                    fan_names[i], level_names[speed], SET_TRIES,
                    now[i] < 0 ? "an error" : now[i] < LEVELS ? level_names[now[i]] : "an unknown level");
        }
    }
    return wrong ? -1 : 0;
}

/* Level reported by the first fan of a group that is not at this level, or -1
 * if they all are or cannot be read. */
static int
other_level(int group, int level)
{
    for (int fan = 0; fan < FANS; fan++) {
        int now = group & FAN(fan) ? i8k_get_fan_level(fan) : -1;
        if (now >= 0 && now != level) {
            return now;
        }
    }
    return -1;
}

/* Level for a name or number, or -1 if it is neither. */
static int
parse_level(const char *arg)
{
    for (int i = 0; i < LEVELS; i++) {
        if (strcmp(arg, level_names[i]) == 0 || (arg[0] == '0' + i && arg[1] == '\0')) {
            return i;
        }
    }
    return -1;
}

/* Read each CPU package temperature in Celsius into temps[package], -1 where
 * there is none. Returns the number found, or -1 if any cannot be read. */
static int
read_cpu_temps(int temps[MAX_CPUS])
{
    glob_t g;
    int count = 0;

    for (int i = 0; i < MAX_CPUS; i++) {
        temps[i] = -1;
    }
    if (glob("/sys/class/hwmon/hwmon*/name", 0, NULL, &g) != 0) {
        return -1;
    }
    for (size_t i = 0; i < g.gl_pathc; i++) {
        int dir = (int)(strrchr(g.gl_pathv[i], '/') - g.gl_pathv[i]);
        char name[32] = "";
        char path[256];
        int package;
        int milli;
        int ok;
        FILE *f = fopen(g.gl_pathv[i], "r");

        if (!f) {
            continue;
        }
        ok = fscanf(f, "%31s", name) == 1;
        fclose(f);
        if (!ok || strcmp(name, "coretemp") != 0) {
            continue;
        }

        /* temp1 is the package sensor, labelled "Package id N" */
        snprintf(path, sizeof(path), "%.*s/temp1_label", dir, g.gl_pathv[i]);
        f = fopen(path, "r");
        ok = f && fscanf(f, "Package id %d", &package) == 1
               && package >= 0 && package < MAX_CPUS;
        if (f) {
            fclose(f);
        }
        if (ok) {
            snprintf(path, sizeof(path), "%.*s/temp1_input", dir, g.gl_pathv[i]);
            f = fopen(path, "r");
            ok = f && fscanf(f, "%d", &milli) == 1;
            if (f) {
                fclose(f);
            }
        }
        if (!ok) {
            count = -1;
            break;
        }
        temps[package] = milli / 1000;
        count++;
    }
    globfree(&g);
    return count;
}

/* Hottest CPU package temperature in Celsius, or -1 if any cannot be read. */
int
cpu_temp()
{
    int temps[MAX_CPUS];
    int max = -1;

    if (read_cpu_temps(temps) <= 0) {
        return -1;
    }
    for (int i = 0; i < MAX_CPUS; i++) {
        if (temps[i] > max) {
            max = temps[i];
        }
    }
    return max;
}

static void
print_cpu_temps()
{
    int temps[MAX_CPUS];

    if (read_cpu_temps(temps) <= 0) {
        fprintf(stderr, "Cannot read CPU temperatures. Try: sudo modprobe coretemp\n");
    }
    for (int i = 0; i < MAX_CPUS; i++) {
        if (temps[i] >= 0) {
            printf("cpu%d_temp:%d\n", i, temps[i]);
        }
    }
}

/* CPU package of a thread, or -1. */
static int
thread_package(int thread)
{
    static signed char known[MAX_THREADS];  /* package + 1, 0 if not read yet */
    char path[96];
    int package;
    FILE *f;

    if (thread < 0 || thread >= MAX_THREADS) {
        return -1;
    }
    if (!known[thread]) {
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", thread);
        f = fopen(path, "r");
        if (!f) {
            return -1;
        }
        if (fscanf(f, "%d", &package) == 1 && package >= 0 && package < MAX_CPUS) {
            known[thread] = (signed char)(package + 1);
        }
        fclose(f);
    }
    return known[thread] - 1;
}

/* Get the load of each CPU package in percent since the last call, -1 where it
 * is not known. The first call only starts the measurement. */
static void
read_cpu_loads(int loads[MAX_CPUS])
{
    static unsigned long long last_busy[MAX_CPUS], last_total[MAX_CPUS];
    unsigned long long busy[MAX_CPUS] = { 0 }, total[MAX_CPUS] = { 0 };
    char line[512];
    FILE *f = fopen("/proc/stat", "r");

    while (f && fgets(line, sizeof(line), f)) {
        /* user nice system idle iowait irq softirq steal; user includes guests */
        unsigned long long t[8] = { 0 };
        int thread;
        int package;

        if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu", &thread,
                   &t[0], &t[1], &t[2], &t[3], &t[4], &t[5], &t[6], &t[7]) < 5
            || (package = thread_package(thread)) < 0) {
            continue;
        }
        for (int i = 0; i < 8; i++) {
            total[package] += t[i];
            busy[package] += i == 3 || i == 4 ? 0 : t[i];
        }
    }
    if (f) {
        fclose(f);
    }
    for (int i = 0; i < MAX_CPUS; i++) {
        loads[i] = -1;
        if (last_total[i] && total[i] > last_total[i] && busy[i] >= last_busy[i]) {
            unsigned long long all = total[i] - last_total[i];
            unsigned long long used = busy[i] - last_busy[i];
            loads[i] = used >= all ? 100 : (int)((used * 100 + all / 2) / all);
        }
        last_busy[i] = busy[i];
        last_total[i] = total[i];
    }
}

static void
print_cpu_loads(void)
{
    int loads[MAX_CPUS];

    read_cpu_loads(loads);
    for (int i = 0; i < MAX_CPUS; i++) {
        if (loads[i] >= 0) {
            printf("cpu%d_load:%d%%\n", i, loads[i]);
        }
    }
}

static void
on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

/* Number in a range with an optional one-letter unit, or -1 if it is not one. */
static int
parse_number(const char *arg, int min, int max, char unit)
{
    char *end;
    long value = strtol(arg, &end, 10);

    if (end == arg || value < min || value > max) {
        return -1;
    }
    if (unit && tolower((unsigned char)*end) == unit) {
        end++;
    }
    return *end ? -1 : (int)value;
}

/* Set one value of a rule. Returns an error text, or NULL if it is fine. */
static const char *
set_option(struct config *cfg, struct rule *rule, const char *key, char *value)
{
    if (strcmp(key, "fans") == 0) {
        rule->group = 0;
        for (char *f = strtok(value, "[], \t"); f; f = strtok(NULL, "[], \t")) {
            int group = parse_group(f);
            if (!group) {
                return "fans must be a list of cpu, rear, sys0, sys1, sys2, sys";
            }
            rule->group |= group;
        }
        return rule->group ? NULL : "fans is empty";
    }
    if (strcmp(key, "above") == 0) {
        rule->above = parse_number(value, 20, 95, 'c');
        return rule->above < 0 ? "temperature must be 20-95" : NULL;
    }
    if (strcmp(key, "below") == 0) {
        rule->below = parse_number(value, 20, 95, 'c');
        return rule->below < 0 ? "temperature must be 20-95" : NULL;
    }
    if (strcmp(key, "above_delay") == 0) {
        rule->above_delay = parse_number(value, 0, 300, 's');
        return rule->above_delay < 0 ? "above_delay must be 0-300 seconds" : NULL;
    }
    if (strcmp(key, "above_profile") == 0) {
        rule->above_profile = parse_level(value);
        if (rule->above_profile == I8K_FAN_LOW) {
            return "above_profile cannot be low, it may stop the fans";
        }
        return rule->above_profile < 0 ? "profile must be medium, high or bios" : NULL;
    }
    if (strcmp(key, "below_profile") == 0) {
        rule->below_profile = parse_level(value);
        return rule->below_profile < 0 ? "profile must be low, medium, high or bios" : NULL;
    }
    if (rule == &cfg->gpu && strcmp(key, "index") == 0) {
        cfg->gpu_index = parse_number(value, 0, 63, 0);
        return cfg->gpu_index < 0 ? "index must be a GPU number from nvidia-smi" : NULL;
    }
    return "unknown setting";
}

/* The config file to use: the one in /etc, else the one next to this program.
 * Returns NULL if neither exists. */
static const char *
find_config(void)
{
    static char path[4096 + sizeof(CONFIG_NAME)];
    ssize_t len;
    char *slash;

    /* A file that exists but cannot be read is reported when it is opened. */
    if (access(CONFIG_PATH, F_OK) == 0) {
        return CONFIG_PATH;
    }
    len = readlink("/proc/self/exe", path, 4096);
    if (len <= 0 || len >= 4096) {
        return NULL;
    }
    path[len] = '\0';
    slash = strrchr(path, '/');
    if (!slash) {
        return NULL;
    }
    strcpy(slash + 1, CONFIG_NAME);
    return access(path, F_OK) == 0 ? path : NULL;
}

/* Read "key: value" lines (a small part of YAML). Plain lines are the CPU rule,
 * indented lines after "gpu:" the GPU rule. */
static int
read_config(const char *path, struct config *cfg)
{
    struct rule *rules[] = { &cfg->cpu, &cfg->gpu };
    char line[256];
    int in_gpu = 0;
    int number = 0;
    int rc = 0;
    FILE *f = fopen(path, "r");

    if (!f) {
        fprintf(stderr, "Cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        const char *error;
        char *key = line;
        char *value;
        char *end;

        number++;
        for (char *c = line; *c; c++) {
            if (*c == '#' && (c == line || isspace((unsigned char)c[-1]))) {
                *c = '\0';
                break;
            }
        }
        end = line + strlen(line);
        while (end > line && isspace((unsigned char)end[-1])) {
            *--end = '\0';
        }
        while (isspace((unsigned char)*key)) {
            key++;
        }
        if (!*key || strcmp(key, "---") == 0) {
            continue;
        }
        value = strchr(key, ':');
        if (value) {
            *value++ = '\0';
            while (isspace((unsigned char)*value)) {
                value++;
            }
            if (key == line) {
                in_gpu = strcmp(key, "gpu") == 0;
            }
            if (key == line && in_gpu) {
                cfg->gpu.enabled = 1;
                error = *value ? "put the gpu settings on indented lines below" : NULL;
            } else {
                error = set_option(cfg, in_gpu ? &cfg->gpu : &cfg->cpu, key, value);
            }
        } else {
            error = "expected \"setting: value\"";
        }
        if (error) {
            fprintf(stderr, "%s line %d: %s\n", path, number, error);
            rc = -1;
        }
    }
    if (ferror(f)) {
        fprintf(stderr, "Cannot read %s: %s\n", path, strerror(errno));
        rc = -1;
    }
    fclose(f);
    for (int i = 0; i < 2 && rc == 0; i++) {
        if (rules[i]->enabled && rules[i]->above <= rules[i]->below) {
            fprintf(stderr, "%s: %s above (%d) must be higher than below (%d)\n",
                    path, rules[i]->name, rules[i]->above, rules[i]->below);
            rc = -1;
        }
    }
    return rc;
}

/* NVIDIA's management library, loaded only when a GPU temperature is needed. */
static void *gpu_device;
static int (*nvml_temperature)(void *device, int sensor, unsigned int *temp);

/* Open a GPU by its nvidia-smi number and get its name. */
static int
gpu_open(int index, char *name, unsigned int size)
{
    int (*init)(void);
    int (*by_index)(unsigned int, void **);
    int (*get_name)(void *, char *, unsigned int);
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW);
    int rc;

    if (!lib) {
        fprintf(stderr, "Cannot read GPU %d: %s\n", index, dlerror());
        return -1;
    }
    *(void **)&init = dlsym(lib, "nvmlInit_v2");
    *(void **)&by_index = dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
    *(void **)&get_name = dlsym(lib, "nvmlDeviceGetName");
    *(void **)&nvml_temperature = dlsym(lib, "nvmlDeviceGetTemperature");
    if (!init || !by_index || !get_name || !nvml_temperature) {
        fprintf(stderr, "Cannot read GPU %d: unsupported NVIDIA library\n", index);
        return -1;
    }
    if ((rc = init()) != 0 || (rc = by_index(index, &gpu_device)) != 0) {
        fprintf(stderr, "Cannot read GPU %d: NVIDIA error %d\n", index, rc);
        gpu_device = NULL;
        return -1;
    }
    if (get_name(gpu_device, name, size) != 0) {
        snprintf(name, size, "unknown name");
    }
    return 0;
}

/* GPU temperature in Celsius, or -1. */
static int
gpu_temp(void)
{
    unsigned int temp;

    if (!gpu_device || nvml_temperature(gpu_device, 0, &temp) != 0 || temp > 200) {
        return -1;
    }
    return (int)temp;
}

/* Take the lock that auto holds while it runs. Returns 1 if another program
 * has it, 0 if it is ours, -1 if it cannot be opened. */
static int
lock_auto(void)
{
    int fd = open(LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);

    if (fd < 0) {
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        return 0;           /* kept until the program ends */
    }
    if (errno == EWOULDBLOCK) {
        close(fd);
        return 1;
    }
    return -1;
}

static void
catch_signals(void)
{
    static const int signals[] = { SIGINT, SIGTERM, SIGHUP };
    struct sigaction sa = { .sa_handler = on_signal };

    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        struct sigaction old;
        /* Keep signals that were already ignored, so nohup works. */
        if (sigaction(signals[i], NULL, &old) == 0 && old.sa_handler != SIG_IGN) {
            sigaction(signals[i], &sa, NULL);
        }
    }
}

/* Print fan speeds and temperatures, once or until stopped. Never sets
 * a fan. */
static int
show(const struct config *cfg, int watch)
{
    int clear = watch && isatty(STDOUT_FILENO);
    char name[96];
    int loads[MAX_CPUS];
    int rc;

    if (cfg->gpu.enabled) {
        gpu_open(cfg->gpu_index, name, sizeof(name));
    }
    if (watch) {
        catch_signals();
        read_cpu_loads(loads);
        usleep(LOAD_FIRST_US);
    }
    for (;;) {
        if (clear) {
            printf("\033[H\033[J");
        }
        rc = fan_speed();
        print_cpu_temps();
        if (watch) {
            print_cpu_loads();
        }
        if (gpu_device) {
            printf("gpu%d_temp:%d\n", cfg->gpu_index, gpu_temp());
        }
        if (!watch) {
            return rc;
        }
        printf(clear ? "\nEvery %d s, Ctrl+C to stop\n" : "\n", AUTO_INTERVAL);
        if (fflush(stdout) != 0) {
            return -1;
        }
        if (!stop) {
            sleep(AUTO_INTERVAL);
        }
        if (stop) {
            return rc;
        }
    }
}

/* Update a rule from its temperature. An unreadable one counts as hot. */
static void
update_rule(struct rule *rule, int temp)
{
    rule->temp = temp;
    if (temp < 0) {
        rule->hot = 1;
    } else if (temp >= rule->above) {
        if (rule->hot_checks * AUTO_INTERVAL >= rule->above_delay) {
            rule->hot = 1;
        }
        rule->hot_checks++;
        return;
    } else if (temp <= rule->below) {
        rule->hot = 0;
    }
    rule->hot_checks = 0;
}

/* Level the rules want for one group. Hot rules win over the others, then the
 * stronger level wins. Returns -1 if no rule covers the group. */
static int
wanted_level(struct rule *const rules[], int count, int group, int *hot)
{
    static const int strength[] = {
        [I8K_FAN_LOW] = 0, [I8K_FAN_MEDIUM] = 1, [I8K_FAN_BIOS] = 2, [I8K_FAN_HIGH] = 3,
    };
    int best = -1;

    *hot = 0;
    for (int i = 0; i < count; i++) {
        const struct rule *rule = rules[i];
        int level = !rule->hot ? rule->below_profile
                  : rule->temp < 0 ? I8K_FAN_HIGH : rule->above_profile;

        if (!rule->enabled || !(rule->group & group) || rule->hot < *hot) {
            continue;
        }
        if (best < 0 || rule->hot > *hot || strength[level] > strength[best]) {
            best = level;
        }
        *hot = rule->hot;
    }
    return best;
}

static void
print_temps(struct rule *const rules[], int count)
{
    const char *separator = "";

    for (int i = 0; i < count; i++) {
        if (!rules[i]->enabled) {
            continue;
        }
        if (rules[i]->temp < 0) {
            printf("%s%s unreadable", separator, rules[i]->name);
        } else {
            printf("%s%s %d C", separator, rules[i]->name, rules[i]->temp);
        }
        separator = ", ";
    }
}

/* Local date and time for the log lines of auto. */
static const char *
date_text(void)
{
    static char text[32];
    time_t now = time(NULL);
    struct tm tm;

    if (!localtime_r(&now, &tm) || !strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm)) {
        return "unknown date";
    }
    return text;
}

/* Switch the fans by temperature until stopped, then hand them to the BIOS, or
 * leave them on high if it does not take them. */
int
auto_mode(struct config *cfg)
{
    static const int groups[] = { GROUP_CPU, GROUP_SYS0, GROUP_SYS1, GROUP_SYS2, GROUP_REAR };
    enum { GROUPS = sizeof(groups) / sizeof(groups[0]) };
    struct rule *const rules[] = { &cfg->cpu, &cfg->gpu };
    struct { int level; int failed; int checks; int restored; } state[GROUPS];
    int all = cfg->cpu.group | (cfg->gpu.enabled ? cfg->gpu.group : 0);
    int keep = cfg->keep_bios & ~all;
    char gpu_name[96] = "";

    if (cpu_temp() < 0) {
        fprintf(stderr, "Cannot read CPU temperature. Try: sudo modprobe coretemp\n");
        i8k_set_fan(all, I8K_FAN_HIGH);
        return -1;
    }
    if (cfg->gpu.enabled) {
        int rc = gpu_open(cfg->gpu_index, gpu_name, sizeof(gpu_name));
        if (rc == 0 && gpu_temp() < 0) {
            fprintf(stderr, "Cannot read the temperature of GPU %d\n", cfg->gpu_index);
            rc = -1;
        }
        if (rc < 0) {
            fprintf(stderr, "Remove the gpu section from the settings to run without it\n");
            i8k_set_fan(all, I8K_FAN_HIGH);
            return -1;
        }
        printf("GPU %d is %s\n", cfg->gpu_index, gpu_name);
    }

    catch_signals();
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < 2; i++) {
        const struct rule *rule = rules[i];
        if (rule->enabled) {
            printf("%s: %s fans %s from %d C (after %d s), %s from %d C down\n",
                   rule->name, group_name(rule->group), level_names[rule->above_profile],
                   rule->above, rule->above_delay, level_names[rule->below_profile], rule->below);
        }
    }
    if (keep) {
        printf("%s fans are left to the BIOS\n", group_name(keep));
    }
    all |= keep;            /* from here on; the high above is for the rules' fans */
    fflush(stdout);
    for (int g = 0; g < GROUPS; g++) {
        state[g].level = -1;
        state[g].failed = 0;
        state[g].checks = 0;
        state[g].restored = 0;
    }

    while (!stop) {
        int send[LEVELS];       /* groups to set, by level */
        int changed = 0;
        int fixed = 0;          /* some fans are on a level other than bios */
        int restoring = 0;      /* fans that fell out of bios */
        int lost[LEVELS + 1];   /* fans to put back to bios, by the level found */
        int given_up[LEVELS + 1];

        for (int g = 0; g < GROUPS; g++) {
            fixed |= state[g].level >= 0 && state[g].level != I8K_FAN_BIOS;
        }
        memset(send, 0, sizeof(send));
        memset(lost, 0, sizeof(lost));
        memset(given_up, 0, sizeof(given_up));
        update_rule(&cfg->cpu, cpu_temp());
        if (cfg->gpu.enabled) {
            update_rule(&cfg->gpu, gpu_temp());
        }

        for (int g = 0; g < GROUPS; g++) {
            int hot;
            int want = wanted_level(rules, 2, groups[g], &hot);
            int due;
            int other;

            if (want < 0 && (keep & groups[g])) {
                want = I8K_FAN_BIOS;
            }
            if (want < 0) {
                continue;
            }
            /* While some fans are on a fixed level, the BIOS of the 7820 moves
             * the others from bios to medium within seconds, however often they
             * are set, and back to bios afterwards. So only put fans back to
             * bios when none is fixed, and not endlessly. */
            other = want == state[g].level && !state[g].failed ? other_level(groups[g], want) : -1;
            if (other >= 0 && want == I8K_FAN_BIOS && !fixed && state[g].restored <= SET_TRIES) {
                int found = other < LEVELS ? other : LEVELS;
                if (state[g].restored++ < SET_TRIES) {
                    lost[found] |= groups[g];
                    send[want] |= groups[g];
                    restoring |= groups[g];
                } else {
                    given_up[found] |= groups[g];
                }
            }
            /* Send a level only when it changes or was lost, as setting fans can
             * disturb others. After a failure, retry at once while hot. */
            due = ++state[g].checks >= AUTO_RESEND && state[g].failed;
            if (want != state[g].level || due || (state[g].failed && hot)
                || (other >= 0 && want != I8K_FAN_BIOS)) {
                send[want] |= groups[g];
                if (want != state[g].level || state[g].failed) {
                    changed |= groups[g];
                }
                state[g].level = want;
                state[g].checks = 0;
            }
        }

        for (int i = 0; i <= LEVELS; i++) {
            const char *name = i < LEVELS ? level_names[i] : "an unknown level";
            if (lost[i]) {
                printf("%s fans were on %s: setting bios again, on %s\n",
                       group_name(lost[i]), name, date_text());
            }
            if (given_up[i]) {
                printf("%s fans still report %s: leaving them, on %s\n",
                       group_name(given_up[i]), name, date_text());
            }
        }
        fflush(stdout);
        for (int g = 0; changed && g < GROUPS; g++) {
            state[g].restored = 0;
        }

        for (int level = 0; level < LEVELS; level++) {
            int failed;

            if (!send[level]) {
                continue;
            }
            failed = i8k_set_fan(send[level], level) < 0;
            for (int g = 0; g < GROUPS; g++) {
                if (failed && (restoring & groups[g])) {
                    state[g].restored = SET_TRIES;      /* no point in more tries */
                } else if (send[level] & groups[g]) {
                    state[g].failed = failed;
                }
            }
            if (!failed && (send[level] & changed)) {
                print_temps(rules, 2);
                printf(": %s fans %s on %s\n", group_name(send[level] & changed),
                       level_names[level], date_text());
                fflush(stdout);
            }
        }
        if (!stop) {
            sleep(AUTO_INTERVAL);
        }
    }

    if (i8k_set_fan(all, I8K_FAN_BIOS) == 0) {
        printf("Stopping: %s fans bios on %s\n", group_name(all), date_text());
        return 0;
    }
    printf("Stopping: %s fans high on %s\n", group_name(all), date_text());
    return i8k_set_fan(all, I8K_FAN_HIGH);
}

int main(int argc, char **argv)
{
    struct config cfg = {
        .cpu = {
            .name = "CPU", .enabled = 1, .group = GROUP_CPU | GROUP_REAR,
            .above = 85, .above_profile = I8K_FAN_HIGH, .above_delay = 15,
            .below = 70, .below_profile = I8K_FAN_BIOS,
        },
        .gpu = {
            .name = "GPU", .enabled = 0, .group = GROUP_SYS0 | GROUP_REAR,
            .above = 80, .above_profile = I8K_FAN_HIGH, .above_delay = 15,
            .below = 65, .below_profile = I8K_FAN_BIOS,
        },
        .gpu_index = 0,
        .keep_bios = GROUP_SYS,
    };
    const char *config_path = NULL;
    int given_group = 0;
    int group;
    int speed = -1;
    int automatic = 0;
    int watch = argc == 2 && strcmp(argv[1], "watch") == 0;
    int bad = 0;
    int arg = 1;
    int rc;

    if (argc > 1 && !watch) {
        given_group = parse_groups(argv[arg]);
        if (given_group) {
            arg++;
        }
        if (arg < argc) {
            automatic = strcmp(argv[arg], "auto") == 0;
            speed = parse_level(argv[arg]);
            arg++;
        }
        if (automatic && arg < argc) {
            config_path = argv[arg++];
        }
        bad = (!automatic && speed < 0) || arg < argc;
    }
    group = given_group ? given_group : GROUP_REAR;
    if (bad) {
        if (strchr(argv[1], ',') && !given_group) {
            fprintf(stderr, "Wrong list of fans: %s (use names with commas and no spaces)\n", argv[1]);
        }
        fprintf(stderr, "Usage: %s [[FANS] LEVEL]\n"
                        "       %s [FANS] auto [FILE]\n"
                        "       %s watch\n"
                        "  no argument: show fan speeds, levels and temperatures (C)\n"
                        "  watch:       show them and the CPU load every few seconds\n"
                        "FANS (if not given: rear for LEVEL, those in the settings for auto):\n"
                        "  one or more of these, separated by commas, such as cpu,rear\n"
                        "  rear:        the two rear fans\n"
                        "  sys:         the three system fans\n"
                        "  sys0:        the system fan for the PCIe cards\n"
                        "  sys1, sys2:  the system fans for the CPUs\n"
                        "  cpu:         the two CPU fans\n"
                        "  all:         rear and system fans (not the CPU fans)\n"
                        "Levels:\n"
                        "  0, low:      lowest level; may stop the fans\n"
                        "  1, medium:   medium\n"
                        "  2, high:     high\n"
                        "  3, bios:     bios (auto): the BIOS controls them; needs the driver option fan_max=3\n"
                        "auto: keep running and set the fans by temperature, using the\n"
                        "  settings in FILE (default %s, or else\n"
                        "  %s next to this program)\n",
                argv[0], argv[0], argv[0], CONFIG_PATH, CONFIG_NAME);
        return 2;
    }

    if (automatic || speed < 0) {
        if (!config_path) {
            config_path = find_config();
        }
        if (config_path && read_config(config_path, &cfg) < 0 && automatic) {
            return 2;
        }
    }
    if (automatic) {
        if (config_path) {
            printf("Settings: %s\n", config_path);
        } else {
            printf("No %s found, using defaults\n", CONFIG_NAME);
        }
        if (given_group) {
            cfg.cpu.group = given_group;
            cfg.gpu.group = given_group;
            cfg.keep_bios = 0;      /* only the fans asked for */
        }
    }
    if (automatic ? ((cfg.cpu.group & GROUP_CPU) && cfg.cpu.below_profile == I8K_FAN_LOW)
                    || (cfg.gpu.enabled && (cfg.gpu.group & GROUP_CPU)
                        && cfg.gpu.below_profile == I8K_FAN_LOW)
                  : (group & GROUP_CPU) && speed == I8K_FAN_LOW) {
        fprintf(stderr, "Warning: low may stop the CPU fans; watch the temperatures\n");
    }

    i8k_fd = open(I8K_PROC, O_RDONLY);
    if (i8k_fd < 0) {
        fprintf(stderr, "Cannot open %s: %s\n", I8K_PROC, strerror(errno));
        if (errno == ENOENT) {
            fprintf(stderr, "Is the driver loaded? Try: sudo modprobe dell_smm_hwmon\n");
        }
        return 1;
    }

    if (automatic) {
        int locked = lock_auto();
        if (locked != 0) {
            if (locked > 0) {
                fprintf(stderr, "auto is already running\n");
            } else {
                fprintf(stderr, "Cannot lock %s: %s\n", LOCK_PATH, strerror(errno));
            }
            close(i8k_fd);
            return 1;
        }
        rc = auto_mode(&cfg);
    } else if (speed >= 0) {
        if (lock_auto() > 0) {
            fprintf(stderr, "Note: auto is running and may change this again\n");
        }
        rc = i8k_set_fan(group, speed);
        if (rc < 0 && speed == I8K_FAN_BIOS) {
            fprintf(stderr, "bios (auto) needs the driver loaded with fan_max=3:\n"
                            "  sudo modprobe -r dell_smm_hwmon\n"
                            "  sudo modprobe dell_smm_hwmon fan_max=3\n");
        }
    } else {
        rc = show(&cfg, watch);
    }
    close(i8k_fd);
    return rc < 0 ? 1 : 0;
}

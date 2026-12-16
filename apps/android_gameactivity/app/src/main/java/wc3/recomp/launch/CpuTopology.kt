package wc3.recomp.launch

import android.os.Process
import java.io.File
import java.util.Locale

/** One CPU that the current process is allowed to run on. */
data class CpuCore(
    val id: Int,
    val label: String,
    val maxFrequencyMhz: Int? = null,
    val capacity: Int? = null
)

/**
 * Reads the CPU affinity of this process, not the device-wide online count.
 * Android can restrict an app to a cpuset; pinning a worker to a CPU outside
 * that set fails with EINVAL, so the settings screen must only offer the CPUs
 * the game process can actually use.
 */
object CpuTopology {
    /* The native affinity syscall receives a 64-bit CPU mask.  Shared by the
     * settings table and the launch bundle so the cap has one owner. */
    internal const val MAX_CPU_ID = 63
    private const val CGROUP_PATH = "/proc/self/cgroup"
    private const val ONLINE_PATH = "/sys/devices/system/cpu/online"
    private const val SELF_STATUS_PATH = "/proc/self/status"
    private const val TASKS_PATH = "/proc/self/task"
    private const val DEV_CPUSET_ROOT = "/dev/cpuset"
    private const val SYS_CGROUP_ROOT = "/sys/fs/cgroup"
    private const val CPU_ROOT = "/sys/devices/system/cpu"

    fun availableCores(): List<CpuCore> =
        allowedCpuIds().map(::cpuCore)

    /* All online device CPUs, independent of the current app cpuset.  Saved
     * preferences and defaults use this list so a temporary narrow cpuset
     * does not permanently rewrite the selected core; the native supervisor
     * pins the main thread when the cpuset includes it again. */
    fun onlineCores(): List<CpuCore> {
        val online = readOnlineCpuIds()
        val ids = if (online.isNotEmpty()) online else allowedCpuIds()
        return ids.map(::cpuCore)
    }

    private fun cpuCore(id: Int): CpuCore {
        val mhz = maxFrequencyMhz(id)
        val label = if (mhz != null) {
            String.format(Locale.US, "CPU %d · %.1f GHz", id, mhz / 1000.0)
        } else {
            "CPU $id"
        }
        return CpuCore(id, label, mhz, cpuCapacity(id))
    }

    /**
     * Picks the most performant core from an already filtered list.  Kernel
     * `cpu_capacity` is the primary metric when every core reports it; else
     * fall back to `cpuinfo_max_freq`, then to the highest id (big cores
     * normally have the highest ids on ARM).
     */
    fun pickBest(cores: List<CpuCore>): CpuCore? {
        if (cores.isEmpty()) return null
        val useCapacity = cores.all { (it.capacity ?: 0) > 0 }
        return cores.maxWithOrNull(
            if (useCapacity) {
                compareBy<CpuCore> { it.capacity ?: 0 }
                    .thenBy { it.maxFrequencyMhz ?: -1 }
                    .thenBy { it.id }
            } else {
                compareBy<CpuCore> { it.maxFrequencyMhz ?: -1 }
                    .thenBy { it.id }
            }
        )
    }

    private fun allowedCpuIds(): List<Int> {
        val online = readOnlineCpuIds()
        fun constrain(ids: List<Int>): List<Int> =
            if (online.isEmpty()) ids else ids.filter { it in online }

        /* 1. The cgroup cpuset is the authoritative process mask.  The old
         *    /proc/self/status lookup read the thread-group leader, which a
         *    vendor scheduler can transiently pin to a subset. */
        val cgroup = constrain(cgroupCpusetIds())
        if (cgroup.isNotEmpty()) return cgroup
        /* 2. Kernel hides cgroupfs: the union of every thread's mask.  Each
         *    thread's mask is already intersected by the kernel with the
         *    process cpuset, and only the leader/RenderThread is transiently
         *    boosted, so the other threads contribute the rest. */
        val threads = constrain(unionThreadCpus())
        if (threads.isNotEmpty()) return threads
        /* 3. Leader, then calling thread, then online device CPUs. */
        val leader = constrain(statusCpuIds(SELF_STATUS_PATH))
        if (leader.isNotEmpty()) return leader
        val self = constrain(
            statusCpuIds("$TASKS_PATH/${Process.myTid()}/status")
        )
        if (self.isNotEmpty()) return self
        if (online.isNotEmpty()) return online

        /* Last resort for a kernel that hides every topology file: the
         * count is not the highest CPU id, but it keeps the screen usable.
         * Both the native 64-bit mask and the product table stop at
         * CPU 63. */
        val count = Runtime.getRuntime().availableProcessors()
            .coerceIn(1, MAX_CPU_ID + 1)
        return (0 until count).toList()
    }

    /*
     * Parse /proc/self/cgroup.  A v1 line with the cpuset controller wins
     * over the unified v2 line when both hierarchies exist.
     */
    internal data class CgroupCpuset(val version: Int, val path: String)

    internal fun parseCgroupCpuset(raw: String): CgroupCpuset? {
        var v1: String? = null
        var v2: String? = null
        for (line in raw.lineSequence()) {
            val first = line.indexOf(':')
            if (first < 0) continue
            val second = line.indexOf(':', first + 1)
            if (second < 0) continue
            val controllers = line.substring(first + 1, second)
            val path = line.substring(second + 1).trimEnd('\r')
            if (path.isEmpty() || !path.startsWith('/')) continue
            if (controllers.isEmpty()) {
                if (line.startsWith("0::") && v2 == null) v2 = path
            } else if (v1 == null &&
                controllers.split(',').any { it.trim() == "cpuset" }
            ) {
                v1 = path
            }
        }
        return v1?.let { CgroupCpuset(1, it) }
            ?: v2?.let { CgroupCpuset(2, it) }
    }

    private fun cgroupCpusetIds(): List<Int> {
        val raw = readText(CGROUP_PATH) ?: return emptyList()
        val cgroup = parseCgroupCpuset(raw) ?: return emptyList()
        val paths = if (cgroup.version == 1) listOf(
            "$DEV_CPUSET_ROOT${cgroup.path}/cpuset.effective_cpus",
            "$DEV_CPUSET_ROOT${cgroup.path}/cpus",
            "$SYS_CGROUP_ROOT/cpuset${cgroup.path}/cpuset.effective_cpus",
            "$SYS_CGROUP_ROOT/cpuset${cgroup.path}/cpus"
        ) else listOf(
            "$SYS_CGROUP_ROOT${cgroup.path}/cpuset.cpus.effective",
            "$SYS_CGROUP_ROOT${cgroup.path}/cpuset.cpus"
        )
        for (path in paths) {
            val ids = readText(path)?.let(::parseCpuList).orEmpty()
            if (ids.isNotEmpty()) return ids
        }
        return emptyList()
    }

    private fun unionThreadCpus(): List<Int> {
        val entries = try {
            File(TASKS_PATH).listFiles()
        } catch (_: Exception) {
            null
        } ?: return emptyList()
        val union = sortedSetOf<Int>()
        for (entry in entries) {
            val ids = statusCpuIds("${entry.absolutePath}/status")
            if (ids.isNotEmpty()) union.addAll(ids)
        }
        return union.toList()
    }

    private fun statusCpuIds(path: String): List<Int> {
        val status = readText(path) ?: return emptyList()
        val line = status.lineSequence()
            .firstOrNull { it.startsWith("Cpus_allowed_list:") }
            ?: return emptyList()
        return parseCpuList(line.substringAfter(':'))
    }

    internal fun readOnlineCpuIds(): List<Int> =
        readText(ONLINE_PATH)?.let(::parseCpuList).orEmpty()

    internal fun parseCpuList(raw: String): List<Int> {
        val ids = sortedSetOf<Int>()
        for (part in raw.trim().split(',')) {
            val token = part.trim()
            if (token.isEmpty()) continue
            val dash = token.indexOf('-')
            if (dash < 0) {
                token.toIntOrNull()?.let { if (it in 0..MAX_CPU_ID) ids.add(it) }
                continue
            }
            val first = token.substring(0, dash).trim().toIntOrNull() ?: continue
            val last = token.substring(dash + 1).trim().toIntOrNull() ?: continue
            if (first > MAX_CPU_ID || last < 0) continue
            val low = maxOf(minOf(first, last), 0)
            val high = minOf(maxOf(first, last), MAX_CPU_ID)
            if (low > high) continue
            for (id in low..high) ids.add(id)
        }
        return ids.toList()
    }

    private fun maxFrequencyMhz(id: Int): Int? {
        val khz = readLong("$CPU_ROOT/cpu$id/cpufreq/cpuinfo_max_freq")
            ?: return null
        if (khz <= 0L) return null
        return (khz / 1000L).toInt()
    }

    private fun cpuCapacity(id: Int): Int? {
        val value = readLong("$CPU_ROOT/cpu$id/cpu_capacity")
            ?: readLong("$CPU_ROOT/cpu$id/topology/core_capacity")
            ?: return null
        if (value <= 0L || value > Int.MAX_VALUE) return null
        return value.toInt()
    }

    private fun readLong(path: String): Long? =
        try {
            File(path).readText().trim().toLongOrNull()
        } catch (_: Exception) {
            null
        }

    private fun readText(path: String): String? =
        try {
            File(path).readText()
        } catch (_: Exception) {
            null
        }
}

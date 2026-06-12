#!/bin/bash
# Runtime p99 hardening — no reboot needed. Run ONCE on test machine.
# Usage: bash setup_p99.sh
set -e

echo "=== SPSC p99 system hardening ==="

# 1. Hugepages: 16 × 2MB = 32MB, enough for 1024-slot ring + overhead
echo 16 > /proc/sys/vm/nr_hugepages
echo "  hugepages: $(cat /proc/sys/vm/nr_hugepages)"

# 2. No turbo — lock to base 3.0 GHz, eliminate turbo-entry transients
if [ -f /sys/devices/system/cpu/intel_pstate/no_turbo ]; then
    echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo
    echo "  no_turbo: $(cat /sys/devices/system/cpu/intel_pstate/no_turbo)"
fi

# 3. Governor = performance on all isolated cores
for c in {9..17}; do
    if [ -f /sys/devices/system/cpu/cpu$c/cpufreq/scaling_governor ]; then
        echo performance > /sys/devices/system/cpu/cpu$c/cpufreq/scaling_governor 2>/dev/null || true
    fi
done
echo "  governor cpu9: $(cat /sys/devices/system/cpu/cpu9/cpufreq/scaling_governor 2>/dev/null || echo n/a)"

# 4. IRQ affinity — push to housekeeping cores (0-8), mask = 0x1FF
echo 01ff > /proc/irq/default_smp_affinity 2>/dev/null || true
for f in /proc/irq/*/smp_affinity; do
    echo 01ff > "$f" 2>/dev/null || true
done
echo "  irq default_affinity: $(cat /proc/irq/default_smp_affinity 2>/dev/null || echo n/a)"

# 5. /dev/cpu_dma_latency — request C0 (no deep sleep) for latency-critical
#    This is the RUNTIME equivalent of intel_idle.max_cstate=1
if [ -c /dev/cpu_dma_latency ]; then
    # Write 0 to request C0. Must hold the fd open for the duration of the
    # benchmark. We start a background process that holds it.
    exec 3>/dev/cpu_dma_latency
    echo -ne '\x00\x00\x00\x00' >&3
    echo "  cpu_dma_latency: C0 requested (fd 3 held)"
fi

echo "=== done ==="

#!/system/bin/sh
# Pin storage, Wi-Fi, GPU, and display IRQs across CPUs 1-3 so CPU0 stays clear
# for single-threaded UI / V8 JS work.
while read -r n rest; do
    irq="${n%:}"
    case "$irq" in
        [0-9]*) ;;
        *) continue ;;
    esac
    case "$rest" in
        *vita-msif*|*memory-card*|*e0900000*|*e0c00000*|*mmc0*|*mmc1*)
            echo 2 > "/proc/irq/$irq/smp_affinity" 2>/dev/null
            ;;
        *e0c10000*|*mmc2*|*mwifiex*|*vita-venezia*|*vita-audio*|*audio-controller*|*e0400000*|*vita-udc*|*dmac*)
            echo 4 > "/proc/irq/$irq/smp_affinity" 2>/dev/null
            ;;
        *psp2sgx*|*e8400000*|*vita-dsi*|*vita-display*|*vita-iftu*|*vita-vip*|*image-format*|*e5040000*)
            echo 8 > "/proc/irq/$irq/smp_affinity" 2>/dev/null
            ;;
    esac
done < /proc/interrupts

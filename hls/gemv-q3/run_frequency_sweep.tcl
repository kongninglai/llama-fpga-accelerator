# Run with the system Tcl interpreter, not inside an open Vivado project:
# tclsh run_frequency_sweep.tcl PROJECT.xpr ?OUTPUT_ROOT? ?JOBS? ?FREQUENCIES_MHZ?
# Example list override: "250 225 200 175 150"
# Each attempt includes csim, synthesis, cosim, export, and routed Vivado build.

proc run_logged {command logfile} {
    puts "Running: $command"
    puts "Log: $logfile"
    flush stdout
    return [catch {exec {*}$command > $logfile 2>@1} message]
}
proc main {args} {
    if {[llength $args] < 1 || [llength $args] > 4} {
        error "Usage: tclsh run_frequency_sweep.tcl PROJECT.xpr ?OUTPUT_ROOT? ?JOBS? ?FREQUENCIES_MHZ?"
    }
    set here $::sweep_here
    set project [file normalize [lindex $args 0]]
    set root [file join $here frequency-sweeps [clock format [clock seconds] -format %Y%m%d-%H%M%S]]
    set jobs 8
    set frequencies {250 240 230 220 210 200 190 180 170 160 150}
    if {[llength $args] > 1} {set root [file normalize [lindex $args 1]]}
    if {[llength $args] > 2} {set jobs [lindex $args 2]}
    if {[llength $args] > 3} {set frequencies [lindex $args 3]}
    if {![file isfile $project]} {error "Missing project: $project"}
    if {![string is integer -strict $jobs] || $jobs < 1} {error "JOBS must be positive"}
    if {![llength $frequencies]} {error "Empty frequency list"}
    set previous 251
    foreach mhz $frequencies {
        if {![string is integer -strict $mhz] || $mhz < 1 || $mhz >= $previous} {
            error "Frequencies must be descending positive integers, maximum 250 MHz"
        }
        set previous $mhz
    }
    foreach tool {vitis_hls vivado} {
        if {[auto_execok $tool] eq ""} {error "$tool is not in PATH; source the Xilinx 2022.2 environment"}
    }
    # Fail before lengthy synthesis when only the sweep script was uploaded.
    foreach name {run_hls.tcl run_vivado.tcl} {
        set path [file join $here $name]
        set f [open $path r]
        set contents [read $f]
        close $f
        if {![regexp -line {^# Q3_SWEEP_API=1$} $contents]} {
            error "Incompatible $path. Copy run_hls.tcl, run_vivado.tcl and run_frequency_sweep.tcl together from the updated repository. No tools were launched."
        }
    }
    if {[file exists $root]} {error "Choose a new output directory: $root"}
    file mkdir $root
    # Archive the scripts for traceability. Do not edit scripts or HLS source
    # during a sweep; run_hls reads src/ relative to its original script.
    set hls_script [file join $here run_hls.tcl]
    set vivado_script [file join $here run_vivado.tcl]
    foreach script [list $hls_script $vivado_script] {
        file copy $script [file join $root [file tail $script]]
    }
    set summary [file join $root summary.tsv]
    set f [open $summary w]
    puts $f "requested_mhz\tperiod_ns\tresult\tattempt_directory"
    close $f
    # Unique catalog versions prevent stale same-version IP reuse between attempts.
    set version_base [clock seconds]
    set index 0
    foreach mhz $frequencies {
        incr index
        set attempt [file join $root ${mhz}MHz]
        file mkdir $attempt
        set period [expr {1000.0/$mhz}]
        set ::env(Q3_HLS_CLOCK_NS) $period
        set ::env(Q3_HLS_WORK_DIR) [file join $attempt hls]
        set ::env(Q3_IP_VERSION) "2.[expr {$version_base+$index}]"
        # Do not inherit quick-build switches that skip correctness checks/export.
        set ::env(Q3_HLS_COSIM) 1
        set ::env(Q3_HLS_EXPORT) 1
        puts "\n=== Trying $mhz MHz ($period ns), IP $::env(Q3_IP_VERSION) ==="
        set hls_failed [run_logged [list vitis_hls -f $hls_script] [file join $attempt hls.log]]
        set ip [file join $::env(Q3_HLS_WORK_DIR) gemv_q236 solution1 impl ip]
        if {$hls_failed} {
            error "HLS process failed at $mhz MHz. Inspect $attempt/hls.log. Stopping: simulation/tool errors must not be hidden by a frequency fallback."
        }
        if {![file isfile [file join $ip component.xml]]} {
            error "HLS exited successfully but the expected export is missing: $ip/component.xml. Check $attempt/hls.log for its actual project/export paths and ensure all three Tcl scripts are updated. This is not evidence of a timing failure."
        }
        set output [file join $attempt hardware]
        set failed [run_logged [list vivado -mode batch -source $vivado_script -tclargs \
            $project $ip $output $mhz $jobs] [file join $attempt vivado.log]]
        set passed [expr {!$failed && [file isfile [file join $output build-success.txt]]}]
        set timing_failed [file isfile [file join $output reports timing-failed.txt]]
        set result [expr {$passed ? "PASS" : ($timing_failed ? "TIMING_FAIL" : "BUILD_ERROR")}]
        set f [open $summary a]
        puts $f "$mhz\t$period\t$result\t$attempt"
        close $f
        if {$passed} {
            set f [open [file join $root selected-build.txt] w]
            puts $f $output
            close $f
            puts "SUCCESS: first passing candidate is $mhz MHz."
            puts "Matching bit/HWH/header: $output"
            puts "Review timing, clock, DRC and utilization reports before board testing."
            return
        }
        if {!$timing_failed} {
            error "Vivado build/configuration failed at $mhz MHz; inspect $attempt/vivado.log. No frequency fallback for unrelated failures."
        }
        puts "Routed timing failed at $mhz MHz; trying the next lower candidate."
    }
    error "No candidate passed routed timing. Reports: $root"
}
set sweep_here [file dirname [file normalize [info script]]]
if {[catch {main {*}$argv} message]} {
    puts stderr $message
    exit 1
}

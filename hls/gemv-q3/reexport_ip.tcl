# Repackage existing synthesized RTL without csynth_design or resetting the project.
# Q3_HLS_PROJECT must name a preserved HLS project, not its solution or IP folder.
# Q3_IP_VERSION must be newer than the version currently in the Vivado BD.
if {![info exists ::env(Q3_HLS_PROJECT)] || ![info exists ::env(Q3_IP_VERSION)]} {
    error "Set Q3_HLS_PROJECT and Q3_IP_VERSION before running reexport_ip.tcl"
}
set project_path [file normalize $::env(Q3_HLS_PROJECT)]
set ip_version $::env(Q3_IP_VERSION)
if {![regexp {^[0-9]+\.[0-9]+$} $ip_version]} {error "Q3_IP_VERSION must be major.minor"}
if {![file isfile [file join $project_path hls.app]] ||
    ![file isfile [file join $project_path solution1 syn report gemv_q2k_u96_csynth.xml]] ||
    ![llength [glob -nocomplain [file join $project_path solution1 syn verilog *.v]]]} {
    error "Expected an existing synthesized gemv_q236/solution1 project at $project_path"
}
# Vitis HLS 2022.2 expects a project basename, not an absolute path.
cd [file dirname $project_path]
open_project [file tail $project_path]
open_solution solution1
puts "Re-exporting preserved RTL as IP $ip_version; no synthesis or clock changes"
export_design -format ip_catalog -version $ip_version
close_project
exit

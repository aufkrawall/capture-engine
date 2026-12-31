CaptureEngine optional LibreHardwareMonitor sensors
==================================================

Nothing has to be installed here by hand. CaptureEngine's bridge is compiled
into captureengine.exe, and the four LibreHardwareMonitor runtime files beside
this README are installed by the build from the official v0.9.6 release, after
verifying the archive against a pinned SHA-256 digest:

  LibreHardwareMonitorLib.dll
  System.Memory.dll
  System.Numerics.Vectors.dll
  System.Runtime.CompilerServices.Unsafe.dll

Nothing else from that release is extracted or shipped. Nvidia.bin is PawnIO's
official module for NVIDIA graphics cards (release 0.2.12 of PawnIO.Modules),
unmodified; see licenses/PawnIO_NOTICE.txt. The licenses and the
redistribution boundary are recorded in
licenses/LibreHardwareMonitor_NOTICE.txt.

What you get
------------

CPU/GPU temperature, package power and GPU fan RPM appear beside the existing
usage values; CPU/GPU core clock, GPU memory clock and GPU core voltage appear
on their own clock rows. CPU clocks show the average followed by the highest
current physical core clock in parentheses. The automatic average uses only
P-cores on hybrid CPUs and all readable physical cores on conventional CPUs;
bus and effective clocks are excluded. Every metric defaults to auto in
[HardwareSensors] and can be set to off, to a source (lhm is this bridge) or to
an exact sensor identifier. The
GPU hotspot and GPU memory temperatures are the exception: they are off until
gpu_hotspot_temperature or gpu_memory_temperature is set to auto.
An exact CPU clock selector overrides the average; off hides both clock values.

The bridge runs as a contained child owned by CaptureEngine's dedicated
sensor-service process: the sensor service starts captureengine.exe again in a
dedicated bridge role, which hosts the .NET Framework runtime that ships with
Windows and drives LibreHardwareMonitorLib directly. No script, interpreter, or
extra binary is involved, and none of this ever runs in a game or hook DLL.
Only LibreHardwareMonitor's CPU and GPU visitors are enabled. With several GPUs,
an automatic selector follows the GPU reporting the highest GPU Core load and
retains it across equal-load samples rather than switching arbitrarily. The
selected identifiers and periodic values are recorded in CaptureEngine's debug
log without recording the plugin's filesystem path.

Except for the CPU clock summary, an automatic selector prefers an exactly
named sensor, then the lowest-numbered instance of that name, and only then
falls back to the highest current reading.
Hardware that numbers its sensors ("GPU Fan 1", "GPU Fan 2") therefore resolves
to one fixed fan instead of alternating between physical fans as their speeds
cross.

CPU sensors need PawnIO plus the elevation service or administrator rights
--------------------------------------------------------------------------

GPU sensors work out of the box, except the hotspot of GeForce RTX 50 cards:
NVIDIA's driver no longer reports it, so CaptureEngine reads it from the card's
own sensors through PawnIO and Nvidia.bin, with the requirements below. It shows
the highest of the six sensors. CPU temperature, package power and core clock
do not: LibreHardwareMonitor 0.9.6 reads those through PawnIO, a separate
Microsoft-signed kernel driver, which only an elevated process can open. That
is either CaptureEngine's optional elevation service, which hosts the sensor
bridge so CaptureEngine itself can run without administrator rights (offered
by the setup, or from the tray menu: "Use elevation service"), or
CaptureEngine running as administrator. Without the driver and one of those,
every one of those rails reads exactly zero.

CaptureEngine bundles the official Microsoft-signed PawnIO installer
(PawnIO_setup.exe) directly in this directory for optional offline setup.
When the driver is missing and CPU sensors are requested, CaptureEngine asks
at startup whether to install it (Yes / No / Don't ask again). If you agree,
it verifies the installer's Authenticode signature and pinned SHA-256 digest,
then runs it under a single UAC administrator prompt.

The driver can also be installed or uninstalled at any time from CaptureEngine:
- Via the system tray icon: right-click the tray icon and select
  "Install PawnIO" or "Uninstall PawnIO".
- Via the command line:
    captureengine.exe --install-pawnio
    captureengine.exe --uninstall-pawnio
  (Both automatically request elevation if invoked from a non-elevated shell).
- Via standard Windows Settings -> Apps -> Installed Apps (PawnIO).

A metric that reads zero is reported as unavailable and omitted from the overlay
rather than shown as a real 0 C, 0 W, 0 MHz or 0 V; a stopped fan is the one
case where zero is kept, because 0 RPM is a genuine reading. The reason is
logged once per run.

# DoorCam S3: initial service setup (ESP-IDF 6.1)

Before installation, save your local sdkconfig (it may contain Wi-Fi/HA
settings), pull the new main branch, enable "Enable app rollback support"
in Bootloader config and choose panic "Print registers and reboot" in
Component config / ESP System Settings. Defaults do not change an existing
sdkconfig automatically. Build and flash **the complete project** over the
service USB/UART. Do not erase the full flash: partition addresses for NVS
and existing applications are unchanged.

Check the running image is the new factory build after flashing. Test two
application-only updates via http://PANEL_IP/firmware before installation,
using build/doorcam_ha_dashboard.bin (not bootloader, partition or merged image).
Close video on both clients and end calls/audio tests. Keep stable power.
The web page reports version and build date/time. Boot validation requires
successful display/UI, I2S initialization, HTTP server and Wi-Fi IPv4;
the pending image is restarted on a 120-second deadline. A valid previous
OTA image must be available for rollback; the factory image is recovery.
Test recovery with USB still accessible. Never assume OTA replaces a service
connection if the bootloader, Wi-Fi or both application slots fail.

http://PANEL_IP/ringtone: upload a WAV (PCM 16-bit signed, mono, 16000 Hz,
10 s maximum), and set/change service password (8-63 printable ASCII,
no spaces). Initially use the 12-character setup code shown on the panel.
The displayed code permits password recovery. HA/card editor continues
to use that code. The service password is saved in NVS, separate from
Wi-Fi/HA credentials. Use only trusted LAN or VPN: this HTTP interface is
not encrypted, and must not be port-forwarded.

On panel: Settings > Sound, tap melody name to cycle presets/custom,
adjust ring volume, tap Listen. WAV is stored in alternating flash banks;
upload does not replace the current melody selection until selected.

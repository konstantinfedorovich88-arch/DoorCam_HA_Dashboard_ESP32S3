# ESP32-S3 live camera preview

The dashboard uses HTTP MJPEG from go2rtc, not the primary RTSP/H.264 stream.
Add a dedicated low-resolution stream to the existing go2rtc configuration
(the example assumes the original stream is named doorcam):

```yaml
streams:
  doorcam_s3: ffmpeg:doorcam#video=mjpeg#width=640#height=360#raw=-r 5
```

Merge this entry into the existing streams mapping; do not replace the other
streams. Change the source name to match your actual go2rtc configuration.
Ensure TCP 1984 is available on the trusted LAN. The default URL uses the
existing HA server IP, 192.168.0.215. Set a different URL under DoorCam video
in idf.py menuconfig if needed. Test the URL in a browser first.

The player accepts JPEG frames up to 640x420, 128 KiB compressed.
It decodes on a worker task, publishes only complete frames and renders
RGB565 on the LVGL task. Buffers are reused in PSRAM. Closing the player
stops the worker after its current HTTP read; reopening during shutdown is
ignored. The screen stays awake during playback. No audio yet.

Build with ESP-IDF 6.1, target esp32s3. Hardware validation required:
open/close repeatedly, interrupt Wi-Fi, check reconnection, verify colors
and touch responsiveness, and verify Frigate occupancy still changes the
camera button. The MJPEG endpoint should not be exposed to the internet.

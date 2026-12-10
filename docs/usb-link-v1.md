# DoorCam USB link v1

Initial isolated transport test; no changes to production firmware yet.

S3 = USB host, P4 = CDC ACM device. Both boards are powered separately from a common regulated 5 V supply via their штатный Type-C power/debug ports. Use the S3 native USB Type-C and P4 native USB 4PIN for data. Keep the inter-board VBUS conductor disconnected until host VBUS sensing and board power paths are verified. Do not assume a three-wire link is USB compliant. Preserve UART debug ports. Use native USB OTG, not USB-UART.
Do not connect until board VBUS source, current limit and reverse-current protection are verified. Separate supplies must not be tied together through VBUS. Confirm common ground and device VBUS sensing per schematic.

Wire format (byte stream, little endian):
- magic: 4 bytes ASCII DCU1
- type: uint8 (1 ping, 2 pong, 3 PCM, 4 status)
- flags: uint8, zero in v1
- payload length: uint16, maximum 640
- sequence: uint32, independent per direction
- payload: length bytes
- CRC32 IEEE: uint32, covering header and payload

PCM: signed 16-bit little endian mono, 16000 Hz, 320 samples per packet.
Ping/pong echoes payload and sequence. Parser must tolerate fragmented and coalesced USB transfers, reject invalid lengths and CRC, and resynchronize on magic. Use bounded queues, drop stale audio rather than blocking capture. Disconnect clears parser and queues. No actuator commands in initial test.

Acceptance: bidirectional 50 packets/s each direction for 10 minutes, report CRC errors, sequence gaps, RTT and queue high-water mark. Repeat unplug/replug. Then integrate microphone and playback separately. Existing RTSP, AI, AEC and dashboard remain unchanged.

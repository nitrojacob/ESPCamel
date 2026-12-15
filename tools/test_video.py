#!/usr/bin/env python3
import os
import sys

# espp::RtspServer only supports RTP/AVP/UDP (not RTP/AVP/TCP interleaved).
os.environ["OPENCV_FFMPEG_CAPTURE_OPTIONS"] = "rtsp_transport;udp|fflags;nobuffer|flags;low_delay|max_delay;0"

import cv2

# Replace with your RTSP stream URI
#uri = "rtsp://192.168.0.125:8554/mjpeg/1"
def main():
    if len(sys.argv) < 2:
        print("Usage: test_motion.py <host> [port]")
        return
    host = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8554
    uri = f"rtsp://{host}:{port}/mjpeg/1"
    print("Connecting to", uri)

    cap = cv2.VideoCapture(uri, cv2.CAP_FFMPEG)
    cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)

    if not cap.isOpened():
        print("Failed to open RTSP stream")
        return

    while True:
        ret, frame = cap.read()
        if not ret:
            print("Failed to read frame")
            break

        cv2.imshow("RTSP MJPEG Stream", frame)
        if cv2.waitKey(1) & 0xFF == ord('q'):
            break

    cap.release()
    cv2.destroyAllWindows()

if __name__ == '__main__':
    main()


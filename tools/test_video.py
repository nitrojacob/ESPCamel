#!/usr/bin/env python3
import cv2

# Replace with your RTSP stream URI
rtsp_url = "rtsp://192.168.0.14:8554/mjpeg/1"

cap = cv2.VideoCapture(rtsp_url)

if not cap.isOpened():
    print("Failed to open RTSP stream")
    exit(1)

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

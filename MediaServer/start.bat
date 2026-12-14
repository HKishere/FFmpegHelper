@echo off
rem 摄像头流媒体 + 画面变化报警
rem   网页（手机看直播/回放）: http://<本机IP>:8080/
rem   RTSP: rtsp://<本机IP>:8554/cam
rem 说明：
rem   - 默认不录像，网页上点“录像”才手动录
rem   - 网格宏块侦测：占比>8% 且持续1.5秒 → 自动保存 前5秒+后55秒 到 rec\alert_*.mp4
rem   - 同时把报警消息(含视频)推到飞书群
rem 调参：--grid-ratio 8 / --grid-diff 12 / --grid-hold 1.5 / --grid-scene 70 / --grid-mask x0,y0,x1,y1
cd /d "%~dp0"
MediaServer.exe --index 0 --size 1280x720 --fps 30 --bitrate 8000
pause

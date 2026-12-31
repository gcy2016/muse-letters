@echo off
cd /d D:\miu\voice-gateway
set PATH=D:\miu\voice-gateway\bin;C:\WINDOWS\system32;C:\WINDOWS
set VG_TTS_PROXY=http://127.0.0.1:10809
set VG_LLM_PROXY=http://127.0.0.1:10809
D:\miu\python311\python.exe gateway.py >> gateway.log 2>&1

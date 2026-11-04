@echo off
cl /nologo /c /MP /std:c++20 /EHsc /utf-8 /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /DNOMINMAX /external:I"%MIOS_FFMPEG%\include" /external:W0 windows\mios.cpp windows\transport.cpp windows\usb.cpp windows\audio.cpp tests\decoder.cpp tests\transport_acceptance.cpp tests\audio_acceptance.cpp /Fo"%MIOS_BUILD%\\"
exit /b %errorlevel%

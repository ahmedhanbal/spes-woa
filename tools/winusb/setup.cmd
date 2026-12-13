@echo off
rem Runs as SYSTEM in the specialize pass, and again at first logon if that did not finish. Log: C:\spes\setup.log
set L=C:\spes\setup.log
if exist C:\spes\setup.done exit /b 0
echo ==== %date% %time% %1 >> %L%
certutil -addstore -f Root C:\spes\SpesTouch\spes-woa-test.cer >> %L% 2>&1
certutil -addstore -f TrustedPublisher C:\spes\SpesTouch\spes-woa-test.cer >> %L% 2>&1
C:\spes\SpesTouch\devcon.exe install C:\spes\SpesTouch\SpesTouch.inf Root\SpesTouch >> %L% 2>&1
if not errorlevel 2 echo ok> C:\spes\setup.done
powercfg /hibernate off >> %L% 2>&1
C:\spes\SpesTouch\devcon.exe status Root\SpesTouch >> %L% 2>&1
exit /b 0

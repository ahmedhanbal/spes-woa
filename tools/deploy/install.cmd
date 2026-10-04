@echo off
set L=C:\spes\install.log
if exist C:\spes\installed.flag exit /b 0
echo [%date% %time%] install start >> %L%
certutil -addstore -f Root C:\spes\drivers\SpesTouch\spes-woa-test.cer >> %L% 2>&1
certutil -addstore -f TrustedPublisher C:\spes\drivers\SpesTouch\spes-woa-test.cer >> %L% 2>&1
C:\spes\drivers\SpesTouch\devcon.exe install C:\spes\drivers\SpesTouch\SpesTouch.inf Root\SpesTouch >> %L% 2>&1
echo devcon exit %errorlevel% >> %L%
echo ok > C:\spes\installed.flag
echo [%date% %time%] install done >> %L%

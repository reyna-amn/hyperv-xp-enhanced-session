@echo off
rem Build everything with WDK 7.1 (Windows XP x86 free build) and collect into .\out
setlocal
if "%WDK%"=="" set WDK=C:\WinDDK\7600.16385.1
set ROOT=%~dp0

if not exist "%WDK%\bin\setenv.bat" (
  echo [ERROR] WDK 7.1 not found at %WDK%
  echo         Install WDK 7.1.0 or run:  set WDK=your_path  then build.cmd
  exit /b 1
)

call "%WDK%\bin\setenv.bat" %WDK%\ fre x86 WXP no_oacr

cd /d "%ROOT%driver"
build -cZg
if not exist "%ROOT%driver\objfre_wxp_x86\i386\hvxp.sys" goto fail

cd /d "%ROOT%mouflt"
build -cZg
if not exist "%ROOT%mouflt\objfre_wxp_x86\i386\hvxpmou.sys" goto fail

cd /d "%ROOT%tools\tcprelay"
build -cZg
if not exist "%ROOT%tools\tcprelay\objfre_wxp_x86\i386\tcprelay.exe" goto fail

cd /d "%ROOT%tools\hvrelay"
build -cZg
if not exist "%ROOT%tools\hvrelay\objfre_wxp_x86\i386\hvrelay.exe" goto fail

cd /d "%ROOT%tools\hvsend"
build -cZg
if not exist "%ROOT%tools\hvsend\objfre_wxp_x86\i386\hvsend.exe" goto fail

if not exist "%ROOT%out" mkdir "%ROOT%out"
copy /y "%ROOT%driver\objfre_wxp_x86\i386\hvxp.sys" "%ROOT%out\" >nul
copy /y "%ROOT%driver\objfre_wxp_x86\i386\hvxp.pdb" "%ROOT%out\" >nul
copy /y "%ROOT%mouflt\objfre_wxp_x86\i386\hvxpmou.sys" "%ROOT%out\" >nul
copy /y "%ROOT%tools\tcprelay\objfre_wxp_x86\i386\tcprelay.exe" "%ROOT%out\" >nul
copy /y "%ROOT%tools\hvrelay\objfre_wxp_x86\i386\hvrelay.exe" "%ROOT%out\" >nul
copy /y "%ROOT%tools\hvsend\objfre_wxp_x86\i386\hvsend.exe" "%ROOT%out\" >nul
copy /y "%ROOT%xp\*.cmd" "%ROOT%out\" >nul
copy /y "%ROOT%xp\*.inf" "%ROOT%out\" >nul
copy /y "%ROOT%xp\*.vbs" "%ROOT%out\" >nul
echo.
echo ===== BUILD OK : files are in %ROOT%out =====
exit /b 0

:fail
echo.
echo ===== BUILD FAILED : see build*.err / build*.log in the folder above =====
exit /b 1

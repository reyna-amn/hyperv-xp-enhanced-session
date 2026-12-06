@echo off
rem ホストへ送る - このアイコンにドロップしたファイルやフォルダーを、
rem ホストのデスクトップの「XPから」フォルダーへコピーします。
rem 拡張セッションで、ホストの C ドライブを共有しておく必要があります。
setlocal
set CONF=\\tsclient\C\hvxp\host\xp-dest.txt
if not exist "%CONF%" (
  echo ホストの C ドライブが見えません。
  echo 拡張セッションの接続画面で「詳細」→「ドライブ」→「ローカル ディスク ^(C:^)」に
  echo チェックを入れて接続し直してください。
  echo （ホスト側で make-shortcut.ps1 を実行済みであることも確認してください）
  pause
  exit /b 1
)
set /p DEST=<"%CONF%"
if not exist "%DEST%" mkdir "%DEST%"
if "%~1"=="" (
  echo 送るファイルやフォルダーを、このアイコンにドラッグ＆ドロップしてください。
  pause
  exit /b 1
)
set FAIL=0
:loop
if "%~1"=="" goto done
echo %~nx1
if exist "%~1\" (
  xcopy "%~1" "%DEST%\%~nx1\" /E /I /Y /Q >nul
) else (
  copy /Y "%~1" "%DEST%\" >nul
)
if errorlevel 1 (
  echo   → 失敗しました
  set FAIL=1
)
shift
goto loop
:done
if "%FAIL%"=="1" (
  echo 一部のファイルを送れませんでした。
  pause
  exit /b 1
)
echo ホストのデスクトップの「XPから」に送りました。
ping -n 3 127.0.0.1 >nul

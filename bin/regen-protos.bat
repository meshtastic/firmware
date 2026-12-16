@ECHO OFF
SETLOCAL

SET "FIELDMETA=%TEMP%\protoc-gen-fieldmeta.exe"
go -C protobufs\tools\protoc-gen-fieldmeta build -o "%FIELDMETA%" . || EXIT /B 1
SET "FIELDMETA_OPTS=target=c,attributes=sensitive"
REM A submodule pinned before the version stamp has neither the helper nor a plugin that accepts the parameter.
REM The helper needs bash (Git for Windows); without it the version is empty.
SET "PROTOBUFS_VERSION="
IF EXIST protobufs\scripts\protobufs-version.sh FOR /F "usebackq delims=" %%V IN (`bash protobufs/scripts/protobufs-version.sh protobufs 2^>NUL`) DO SET "PROTOBUFS_VERSION=%%V"
IF EXIST protobufs\scripts\protobufs-version.sh SET "FIELDMETA_OPTS=%FIELDMETA_OPTS%,protobufs_version=%PROTOBUFS_VERSION%"

cd protobufs
..\nanopb-0.4.9\generator-bin\protoc.exe --experimental_allow_proto3_optional "--plugin=protoc-gen-fieldmeta=%FIELDMETA%" "--nanopb_out=-S.cpp -v:..\src\mesh\generated" "--fieldmeta_out=%FIELDMETA_OPTS%:..\src\mesh\generated" -I=..\protobufs\ ..\protobufs\meshtastic\*.proto
GOTO eof

:eof
ENDLOCAL
EXIT /B %ERRORLEVEL%

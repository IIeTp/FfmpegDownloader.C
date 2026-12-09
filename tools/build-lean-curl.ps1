param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Compiler,
    [Parameter(Mandatory)][string]$Make,
    [Parameter(Mandatory)][string]$ResourceCompiler,
    [string]$BuildDirectory = '_artifacts/curl-schannel',
    [string]$InstallDirectory = '_artifacts/deps/curl-schannel',
    [ValidateRange(1, 128)][int]$Jobs = 4
)

$ErrorActionPreference = 'Stop'
$InstallDirectory = [IO.Path]::GetFullPath($InstallDirectory)
$flags = @(
    "-DCMAKE_C_COMPILER=$Compiler", "-DCMAKE_MAKE_PROGRAM=$Make",
    "-DCMAKE_RC_COMPILER=$ResourceCompiler",
    '-DCMAKE_BUILD_TYPE=Release', "-DCMAKE_INSTALL_PREFIX=$InstallDirectory",
    '-DBUILD_CURL_EXE=OFF', '-DBUILD_TESTING=OFF', '-DBUILD_EXAMPLES=OFF',
    '-DBUILD_LIBCURL_DOCS=OFF', '-DBUILD_MISC_DOCS=OFF',
    '-DBUILD_SHARED_LIBS=ON', '-DBUILD_STATIC_LIBS=OFF',
    '-DCURL_USE_SCHANNEL=ON', '-DCURL_USE_OPENSSL=OFF',
    '-DUSE_NGHTTP2=OFF', '-DUSE_NGTCP2=OFF', '-DCURL_USE_LIBPSL=OFF',
    '-DCURL_ZLIB=OFF', '-DCURL_BROTLI=OFF', '-DCURL_ZSTD=OFF', '-DCURL_USE_LIBSSH2=OFF'
)
foreach ($protocol in 'DICT', 'FILE', 'FTP', 'GOPHER', 'IMAP', 'LDAP', 'LDAPS', 'MQTT', 'POP3',
    'RTSP', 'SMTP', 'TELNET', 'TFTP', 'WEBSOCKETS', 'IPFS') {
    $flags += "-DCURL_DISABLE_${protocol}=ON"
}

cmake -S $Source -B $BuildDirectory -G 'MinGW Makefiles' @flags
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build $BuildDirectory --parallel $Jobs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --install $BuildDirectory
exit $LASTEXITCODE

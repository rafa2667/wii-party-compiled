# Compila el lanzador de Windows desde codigo-fuente.
#   compilar.ps1            solo el lanzador (deja el .exe en juego\ y en para-compartir\)
#   compilar.ps1 -Juego     ademas aplica los cambios al juego instalado en juego\
#   compilar.ps1 -Zip       ademas rehace para-compartir\Wii Party Compiled.zip
param([switch]$Juego, [switch]$Zip, [int]$Hilos = [Math]::Max(1, [Environment]::ProcessorCount - 2))
$raiz = $PSScriptRoot; $exe = 'Wii Party Compiled.exe'; $des = 'Desinstalar Wii Party Compiled.exe'; $antes = $env:PATH
# windres falla con espacios en la ruta: se compila desde una unidad temporal.
$letra = 'W', 'V', 'U', 'T', 'S', 'R' | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -First 1
subst "${letra}:" $raiz
try {
    $h = "${letra}:\herramientas"
    $env:PATH = "$h\python;$h\ninja;$h\cmake\cmake-4.4.3-windows-x86_64\bin;$h\mingw\MinGW\bin;$antes"
    $c = "${letra}:\compilacion"
    if ((Test-Path "$c\CMakeCache.txt") -and -not (Select-String -Path "$c\CMakeCache.txt" -Pattern "CMAKE_HOME_DIRECTORY:INTERNAL=${letra}:" -Quiet)) { Remove-Item $c -Recurse -Force }
    # La version y el numero de compilacion salen siempre de launcher\CMakeLists.txt
    cmake -S "${letra}:\codigo-fuente\launcher" -B $c -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -UWP_LAUNCHER_VERSION -UWP_LAUNCHER_BUILD | Select-Object -Last 1
    if ($LASTEXITCODE) { throw 'CMake no pudo preparar la compilacion' }
    cmake --build $c --parallel $Hilos | Select-String ' error |error:|warning:|FAILED|Linking CXX exe|no work' | ForEach-Object Line
    if ($LASTEXITCODE) { throw 'Fallo la compilacion' }
} finally { $env:PATH = $antes; subst "${letra}:" /D }
Copy-Item "$raiz\compilacion\$exe" "$raiz\para-compartir" -Force
Copy-Item "$raiz\compilacion\desinstalar.exe" "$raiz\para-compartir\$des" -Force
if (Test-Path "$raiz\juego") {
    Copy-Item "$raiz\compilacion\$exe" "$raiz\juego" -Force
    if ($Juego) {
        $p = Start-Process "$raiz\juego\$exe" '--install' -WorkingDirectory "$raiz\juego" -PassThru; $null = $p.Handle; $p.WaitForExit()
        "juego: salida $($p.ExitCode) (0 = bien); registro en juego\game\build\install.log"
    }
}
if ($Zip) {
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $t = Join-Path $env:TEMP "wpc-$PID"; $d = "$t\Wii Party Compiled"; New-Item -ItemType Directory -Force $d | Out-Null
    Copy-Item "$raiz\para-compartir\$exe", "$raiz\para-compartir\$des", "$raiz\para-compartir\LEEME.txt" $d
    [IO.Compression.ZipFile]::CreateFromDirectory("$raiz\codigo-fuente", "$d\codigo-fuente.zip", 'Optimal', $true)
    $z = "$raiz\para-compartir\Wii Party Compiled.zip"; if (Test-Path $z) { Remove-Item $z }
    [IO.Compression.ZipFile]::CreateFromDirectory($d, $z, 'Optimal', $true); Remove-Item $t -Recurse -Force
    "ZIP listo: $z"
}

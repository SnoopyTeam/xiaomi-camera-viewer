# Xiaomi Camera Viewer · Dual ES R17

[Changes / Cambios](CHANGELOG.md) · [Test notes and limitations](docs/R17-technical-report.md) · [Original manual](README.upstream.md) · [Issue #20](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/issues/20)

## English

Community Windows build for the C300 Dual and CW100 Dual. This branch builds on [Xiaomi Camera Viewer](https://github.com/lubos-hnanicek/xiaomi-camera-viewer) and [smanlin’s PR #25](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/pull/25) at `ad16059`, including the Mi 360° 2K Pro work. R17 is a fork revision. Upstream downloads and updates follow the original project and may replace these changes.

1. Add the second lens in the camera manager. Select **High** for each lens. The tested dual cameras delivered 2304 × 1296 per lens.
2. On CW100 Dual, enable **Panorama** and use **Align** to adjust overlap, height and blending. Auto layout gives the panorama two columns. The viewer combines the images for display only.
3. Open a microSD clip and select **Both lenses**. The first lens can start while the second loads. Other devices stay live. Use the wheel to zoom, drag to pan and double-click to reset.
4. Choose Spanish in **Language**. Windows sign-in launch and tray options are opt-in. Use **Exit** to shut down fully when close-to-tray is enabled.

## Español

Versión comunitaria para Windows con ajustes específicos para la C300 Dual y la CW100 Dual. Incluye la compatibilidad con la Mi 360° 2K Pro aportada por smanlin. Las actualizaciones del proyecto original pueden sustituir las mejoras de esta rama.

1. Añade la segunda lente en el gestor de cámaras y selecciona calidad alta en ambas. En las dos cámaras duales probadas se alcanzaron 2304 × 1296 por lente.
2. En la CW100 Dual, activa la panorámica y ajusta el solapamiento, la altura y la transición entre imágenes. En la cuadrícula automática ocupa dos columnas. Los vídeos se siguen grabando por separado.
3. Abre un vídeo de la microSD y activa ambas lentes. La primera puede empezar mientras carga la segunda. Las demás cámaras siguen en directo. Usa la rueda para ampliar, arrastra para desplazarte y haz doble clic para restablecer la vista.
4. Elige español en el menú de idioma. El inicio con Windows y la bandeja son opcionales. Si configuras el cierre a la bandeja, usa la opción de salir para cerrar el programa por completo.

## Build / Compilación

Windows x64 · Visual Studio 2022 Desktop development with C++ and Windows SDK · CMake · Ninja · Go · MinGW-w64 GCC for cgo. See the [original build guide](README.upstream.md) for prerequisites. Close any running copy before testing. Both versions may share settings.

Desde PowerShell, con las herramientas anteriores instaladas, cierra el visor antes de probar la compilación. Las versiones pueden compartir la configuración.

```powershell
git clone --branch dual-es-r17 https://github.com/SnoopyTeam/xiaomi-camera-viewer.git
Set-Location xiaomi-camera-viewer
.\scripts\fetch-deps.ps1 -Architecture x64
.\scripts\build.ps1 -Architecture x64 -Configuration RelWithDebInfo -Jobs 4 -Package
ctest --test-dir build/msvc -C RelWithDebInfo --output-on-failure
Push-Location bridge
go test ./...
Pop-Location
```

[MIT license](LICENSE) · [Third-party notices](THIRD-PARTY-NOTICES.md). Credits to lubos-hnanicek, smanlin, the upstream contributors and go2rtc.

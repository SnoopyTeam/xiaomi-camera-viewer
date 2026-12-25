# Dual ES · R1–R17

The revisions below describe milestones in the development of this branch. R17 includes the cumulative changes.

Las revisiones resumen la evolución de esta rama. La R17 acumula los cambios anteriores.

| Rev. | English | Español |
| --- | --- | --- |
| R1 | Saved Spanish UI and model-specific MIoT settings for C300 Dual and CW100 Dual, including night vision, audio, detection and SD recording. | Idioma español persistente y ajustes MIoT por modelo para visión nocturna, audio, detección y grabación en microSD. |
| R2 | Retry D3D11 render target creation to fix a blank panel after restoring the window. | Corrección del panel en blanco al restaurar la ventana mediante reintentos de creación de la superficie de vídeo. |
| R3 | Optional second live lens over the same device session. | Segunda lente opcional en directo, con una sesión compartida por cámara. |
| R4 | Diagnostic resize and manual refresh shortcut Ctrl+Shift+F5. | Prueba de redimensionado y recuperación manual con Ctrl+Mayús+F5. |
| R5 | Correct maximized window placement across monitors, including negative screen coordinates. Recheck after restore, display changes and resume. | Restauración de ventanas maximizadas en varios monitores, incluso con coordenadas negativas. Revisión al cambiar de pantalla o reanudar el equipo. |
| R6 | Experimental pan and tilt for C300 Dual lens 1. Hide controls on fixed lenses. | Movimiento experimental de la lente 1 de la C300 Dual. Se ocultan los controles en las lentes fijas. |
| R7 | High now requests profile 3 on both lenses of both dual models. Observed resolution rose from 848 × 480 to 2304 × 1296. Explicit numeric profiles remain available. | Calidad alta con perfil 3 en las dos lentes de ambos modelos duales. La resolución observada pasó de 848 × 480 a 2304 × 1296. Se mantienen los perfiles numéricos. |
| R8 | Experimental per-lens microSD playback with alternate channel lookup. | Reproducción experimental por lente desde la microSD con búsqueda en un canal alternativo. |
| R9 | Clear stale day, hour and clip lists on camera changes, including empty cards. | Limpieza de días, horas y clips al cambiar de cámara, incluso con tarjetas vacías. |
| R10 | Keep unrelated devices live during SD browsing and protect active recordings. | Directo de otras cámaras al consultar la tarjeta y protección de grabaciones en curso. |
| R11 | Wheel zoom from 1× to 8×, drag, reset, temporary zoom and Alt-drag tile reordering. Live previews during playback. | Zoom de 1× a 8×, desplazamiento, restablecimiento, ampliación temporal y reordenación con Alt y arrastre. Miniaturas en directo durante la reproducción. |
| R12 | Shared dual SD timeline with pause and seeking across clips. | Línea de tiempo compartida con pausa y saltos entre clips de ambas lentes. |
| R13 | Fix both panes waiting for the second recording. Allow late joins and clear missing frames. | Corrección del bloqueo de ambos paneles al cargar la segunda grabación. La segunda lente se incorpora cuando está disponible y se retiran los fotogramas obsoletos. |
| R14 | CW100 Dual panorama in focused live view and SD playback with saved alignment. | Panorámica de la CW100 Dual en vista ampliada y microSD con alineación guardada. |
| R15 | Two-column panorama in Auto, single-lens fallback, Tab navigation and release of idle surfaces. | Panorámica de dos columnas en modo automático, vista de una lente si la otra falla, navegación con Tab y liberación de superficies inactivas. |
| R16 | Reuse frames, adapt mip levels and wait for frame events. Hover over the live counter for CPU, memory and UI frame rate. | Reutilización de fotogramas, niveles de textura adaptativos y espera por eventos. El contador de directos muestra CPU, memoria y FPS de la interfaz al pasar el ratón. |
| R17 | Optional Windows startup, hidden launch, minimize or close to tray, Explorer recovery and second-launch restore. | Inicio opcional con Windows, arranque oculto, minimizar o cerrar a la bandeja, recuperación tras reiniciar Explorer y restauración al abrir de nuevo. |

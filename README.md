# FrameGen Vega

Generación de frames estilo Lossless Scaling, hecha para **gráficos integrados** (AMD Radeon Vega 8 / Ryzen 7 5875U, Windows 11).

**Descarga:** pestaña [Releases](../../releases) → `FrameGenVega.exe` (instrucciones en `LEEME.txt` dentro del .zip).

## Qué hace
- **x2** y **adaptativo** (llega a los Hz de la pantalla).
- **FSR 1** (AMD FidelityFX, MIT) para agrandar el juego a pantalla completa con nitidez.
- Atajo **Ctrl+Alt+F**, contador de FPS en pantalla.
- Captura con DXGI Desktop Duplication (no se mete en el juego, no toca anticheats).

## Cómo funciona
1. Pirámide de luminancia (1/2 … 1/16).
2. Estimación de movimiento bilateral jerárquica (ZSAD 3x3, mediana en el nivel grueso, refinamiento a 1/4).
3. Warp a resolución completa eligiendo entre 9 vectores candidatos; en oclusiones usa el frame más cercano.
4. Ritmo: x2 por eventos y adaptativo sincronizado con el vblank de DWM.

Cada compilación pasa una autoprueba en GitHub Actions (GPU simulada WARP + modelo de costo de la Vega 8) y una prueba en vivo.

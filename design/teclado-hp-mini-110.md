# Teclado HP Mini 110-1000 (español)

Referencia tomada de la foto del teclado físico de la HP Mini 110-1000
(17/12/2026). Distribución en español, teclado compacto con fila de funciones
y bloque de navegación a la derecha.

## Disposición física (filas de arriba a abajo)

```text
esc  F1   F2   F3   F4   F5   F6   F7   F8   F9   F10  F11  F12  pausa   impr pant   supr
     (íconos de funciones: suspensión, brillo, volumen, etc.)

º    1!   2"   3#   4$   5%   6&   7/   8(   9)   0=   '?   ¡¿

Q    W    E€   R    T    Y    U    I    O    P    ´    ¨

A    S    D    F    G    H    J    K    L    Ñ         ]+        intro

bloq ↑  Z    X    C    V    B    N    M    ,;   .:   -_          ↑
mayús
ctrl   fn   alt  [espacio]  alt gr  menú  ctrl   ←    ↓    →   (nav: inicio/repág/fin/avpág)
```

Notas de la foto:
- La tecla física **`]`/`+`** está a la derecha de la zona de `L`/`Ñ`, antes de
  `intro`: sin `Shift` da `]` (brillo + en el lector) y con `Shift` da `+`
  (subir tamaño de texto). Al usuario le sirven ambos atajos así; la app ignora
  la tecla `Shift` para que el `+` con `Shift` funcione igual.
- Las leyendas **`{` y `[`** se obtienen con **AltGr**; los atajos actuales de
  `[` y `]` (brillo -/+) se mantienen porque funcionan en la Mini.
- La tecla de `-`/`_` está en la fila inferior de letras, a la izquierda de
  `Shift derecho`.
- El bloque de navegación (`inicio`, `repág`, `fin`, `avpág`, `supr`) y las
  flechas están a la derecha; `supr` comparte leyenda `pet sis` (PetSis/SysRq).
- El teclado no tiene keypad numérico ni teclas de Windows dedicadas.

## Estado de atajos en la app

La app usa `ev->key.keysym.sym` de SDL (sin mirar `Shift`/modificadores).
Actualmente acepta para incrementar texto/brillo:
`SDLK_EQUALS`, `SDLK_PLUS` y `SDLK_KP_PLUS`; para bajar: `SDLK_MINUS` y
`SDLK_KP_MINUS`. En la Mini `]` sin Shift da `SDLK_RIGHTBRACKET` (brillo +) y
`+` con Shift da `SDLK_PLUS`; `L` es interlineado, `,`/`.` achica/agranda
texto, `B` abre búsqueda y `H` muestra/oculta el reloj.
No hace falta cambiar `[`/`]`; queda pendiente probar el resto del teclado si
se agregan nuevos atajos.

SDL en KMSDRM usa su keymap US por defecto: la tecla física `Ñ` manda
`KEY_SEMICOLON` (código evdev 39) y entrega `;`/`:` como texto. La app traduce
en `SDL_TEXTINPUT` `;` → `ñ` y `:` → `Ñ` (UTF-8) para búsqueda, contraseña
WiFi y URL de sync; letras y números ya llegan bien con este teclado.

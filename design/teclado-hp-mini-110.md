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

A    S    D    F    G    H    J    K    L    Ñ    {[   }]   +*      intro

bloq ↑  Z    X    C    V    B    N    M    ,;   .:   -_          ↑
mayús
ctrl   fn   alt  [espacio]  alt gr  menú  ctrl   ←    ↓    →   (nav: inicio/repág/fin/avpág)
```

Notas de la foto:
- La tecla de **`+`/`*`** está a la derecha de `Ñ`/`{}`/`[]` en la zona de
  `intro`; no es la tecla `=` del bloque numérico. Hay que verificar en la
  Mini qué símbolo SDL llega al apretarla con y sin `Shift`.
- La tecla de `-`/`_` está en la fila inferior de letras, a la izquierda de
  `Shift derecho`.
- El bloque de navegación (`inicio`, `repág`, `fin`, `avpág`, `supr`) y las
  flechas están a la derecha; `supr` comparte leyenda `pet sis` (PetSis/SysRq).
- El teclado no tiene keypad numérico ni teclas de Windows dedicadas.

## Estado de atajos en la app

La app usa `ev->key.keysym.sym` de SDL (sin mirar `Shift`/modificadores).
Actualmente acepta para incrementar texto/brillo:
`SDLK_EQUALS`, `SDLK_PLUS` y `SDLK_KP_PLUS`; para bajar: `SDLK_MINUS` y
`SDLK_KP_MINUS`. En la Mini queda pendiente capturar el keycode real de la
tecla física `+*` (y de `[`/`]`, `-`, `F`, etc.) para dejar los atajos
cómodos según este layout.

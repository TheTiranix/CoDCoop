// Compañero caido en la brujula: una cruz roja que titila en lugar de su flecha, igual en CoD1/UO (core.cpp) y CoD2
// (cod2.cpp). El juego ya ubica a cada compañero por direccion y distancia (lejos queda en el borde): solo se cambia lo
// que dibuja ahi. La cruz son rectangulos con la textura "white" del juego, sin agregar imagenes.
#pragma once
#include <windows.h>

namespace compass {

// r = x, y, ancho y alto de la flecha; fill(x, y, ancho, alto, color)
template <class Fill> void DrawFallen(const float* r, Fill fill)
{
    if (GetTickCount() % 900 >= 600) return;  // titila: 0,6 s si, 0,3 s no
    static const float black[4] = {0, 0, 0, 1}, red[4] = {1, 0.1f, 0.1f, 1};
    float cx = r[0] + r[2] / 2, cy = r[1] + r[3] / 2, arm = r[2] * 0.5f, thick = r[2] * 0.17f, border = r[2] * 0.09f;
    for (int i = 0; i < 4; ++i) {  // primero las dos barras negras, mas grandes (el borde), y encima las rojas
        float a = arm + (i < 2 ? border : 0), t = thick + (i < 2 ? border : 0);
        float w = i & 1 ? t : a, h = i & 1 ? a : t;
        fill(cx - w, cy - h, 2 * w, 2 * h, i < 2 ? black : red);
    }
}

}  // namespace compass

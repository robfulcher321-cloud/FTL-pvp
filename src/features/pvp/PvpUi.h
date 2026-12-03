#pragma once

// FTL PvP: how our own buttons look under the mouse (play-test 2026-12-03:
// "they don't light up and have no press animation"). Every button the PvP
// screens draw (lobby panel, organised game, spectating bar) asks this for its
// colour and offset: lighter while the mouse is over it, pressed in (darker,
// shifted down a pixel) while the left button is held on it and for a moment
// after a click - our buttons act on the press, so the click itself must show.

#include "Global.h"
#include <cstdint>

struct PvpUiMouse { int downX = -1, downY = -1; uint64_t downAt = 0; bool held = false; };
PvpUiMouse &PvpUiMouseState(); // PvpHooks.cpp keeps it from CApp::OnLButtonDown / OnLButtonUp

// fill: the button's normal colour, changed in place; returns how far down to draw the label (0 or 1).
int PvpUiButtonState(int x, int y, int w, int h, GL_Color &fill, bool enabled = true);

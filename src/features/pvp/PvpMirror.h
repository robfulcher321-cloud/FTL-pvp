#pragma once

// The opponent's ship is drawn mirrored left to right in a PvP fight, so that
// it faces ours (PvpArena.cpp, "The opponent faces us"). For drawing code
// outside PvpArena.cpp that puts a picture with digits, letters or a
// direction of its own into a ship's view.

// True while FTL is drawing inside the opponent's mirrored view.
bool PvpArenaMirrorDrawing();

// For the length of a scope: what is drawn is turned back left to right about
// the line x = centreX (in the coordinates being drawn in), so it stays where
// the mirror put it and reads the right way round. Does nothing outside the
// mirrored view.
struct PvpUnflip
{
    bool on;
    explicit PvpUnflip(float centreX);
    ~PvpUnflip();
    PvpUnflip(const PvpUnflip &) = delete;
    PvpUnflip &operator=(const PvpUnflip &) = delete;
};

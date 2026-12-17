// haven-local: HDR output (see haven_hdr.cpp). The game still draws its normal 8-bit picture; only the last step to the
// screen changes. With HDR off, or on a screen without HDR, none of this runs.
#pragma once

struct HavenHdrPicture
{
    unsigned hudTex = 0;                         // R8 mask: 2D text / dials / menus (0 = none known, so no highlights)
    float hudRect[4] = {0.0f, 0.0f, 1.0f, 1.0f}; // the picture inside hudTex: u0, v0, u1, v1 (top first)
    float dst[4] = {0.0f, 0.0f, 1.0f, 1.0f};     // the picture inside the window: left, top, right, bottom (0..1)
    bool world = false;                          // the picture holds 3D scenery (false: movies, logos)
};

struct HavenHdrLook
{
    int strength = 1; // 0 = low, 1 = normal, 2 = high
    int paper = 0;    // nits of normal white; 0 = as bright as Windows shows other programs
    int peak = 0;     // nits of the brightest highlights; 0 = what the screen reports
    bool vivid = false;
};

using HavenHdrLoader = void *(*)(const char *);

// Call right after BeginDrawing, with the window's OpenGL context current. True = HDR is live for this frame and drawing
// goes to an off-screen picture; havenHdrPictureDone and havenHdrPresent must follow.
bool havenHdrBegin(void *window, HavenHdrLoader load, bool want, int width, int height);
void havenHdrPictureDone();                                                                   // before any overlay is drawn
void havenHdrPresent(const HavenHdrPicture &picture, const HavenHdrLook &look, int interval); // after the overlays

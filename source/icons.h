// Tab icons (house, compass, cards, magnifier, gear), as in the Stremio apps. Drawn once at start-up
// from distance functions into small textures with smooth (anti-aliased) edges, then drawn 1:1.
#pragma once

namespace icons {

enum Icon { Board, Discover, Library, Offline, Search, YouTube, Party, Settings, Count };  // (the tabs, in order)

bool init();  // after C2D_Prepare
void exit();
// 32 x 32 at (x, y); on = the lit colour (and the filled house).
void draw(int icon, bool on, float x, float y, float depth);
// Recolours them (C2D_Color32 colours; the alpha ignored): dim = not picked, lit = the picked tab (themes).
void setColors(unsigned int dim, unsigned int lit);

}  // namespace icons

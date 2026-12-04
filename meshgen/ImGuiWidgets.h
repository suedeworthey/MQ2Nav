//
// ImGuiWidgets.h
//

#pragma once

class NavMesh;

// linkAreas: also list the areas that only off-mesh links can use (the ledge drops)
bool AreaTypeCombo(NavMesh* navMesh, uint8_t* areaType, bool linkAreas = false);

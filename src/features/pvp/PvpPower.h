#pragma once

// FTL PvP: the one call Hyperspace's crew-ability code makes into the PvP
// feature (ActivatedPower::PreparePower is Hyperspace's own C++, not an FTL
// function, so it can't be hooked the usual way).
//
// Returns true when the ability must not start here: on the guest, abilities
// only start when the host's did (the player's press is sent to the host).
class ActivatedPower;
bool PvpInterceptPower(ActivatedPower *power);

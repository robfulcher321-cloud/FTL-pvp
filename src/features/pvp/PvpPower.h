#pragma once

// FTL PvP: the one call Hyperspace's crew-ability code makes into the PvP
// feature (ActivatedPower::PreparePower is Hyperspace's own C++, not an FTL
// function, so it can't be hooked the usual way).
//
// Returns true when the ability must not start here: on the guest, abilities
// only start when the host's did (the player's press is sent to the host).
class ActivatedPower;
bool PvpInterceptPower(ActivatedPower *power);

// True for a crew member the guest's player owns, on the host's copy of a PvP
// fight. FTL and Hyperspace treat everything that isn't ship 0's as an AI
// enemy's: abilities checked against the enemy requirements, fired by the AI
// when it sees fit (Hyperspace's auto-activation, FTL's vanilla "fighting
// crew" rule, the AI's ActivatePower). For these crew the player decides, as
// for ship 0's (play-test 2026-12-03: the guest could never use an ability,
// and the host's AI fired them - the Devotees teleporting by themselves, the
// Spider Queen pulling hurt boarders home).
class CrewMember;
bool PvpCrewIsGuestPlayers(CrewMember *crew);

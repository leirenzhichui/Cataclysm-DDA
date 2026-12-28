#pragma once
#ifndef CATA_SRC_OFFSCREEN_CASUALTIES_H
#define CATA_SRC_OFFSCREEN_CASUALTIES_H

#include <vector>

class monster;

namespace offscreen
{
// Returning a corpse to the map can immediately revive it at its own
// location or an adjacent one, including across a submap boundary.
// Reserve the survivors' positions first, for the entire map load.
class casualty_batch
{
    public:
        casualty_batch();
        ~casualty_batch();
        casualty_batch( const casualty_batch & ) = delete;
        casualty_batch &operator=( const casualty_batch & ) = delete;
        static void defer( monster &casualty );
    private:
        casualty_batch *previous;
        std::vector<monster> pending;
};
} // namespace offscreen

#endif

#pragma once
#ifndef CATA_SRC_VEHICLE_REDRAW_H
#define CATA_SRC_VEHICLE_REDRAW_H

#include <chrono>

// A batch is local to a single vehmove pass. Only presentation can be
// deferred; the simulation and the driver's view still advance every step.
class vehicle_redraw_batch
{
    public:
        using clock = std::chrono::steady_clock;

        explicit vehicle_redraw_batch( const clock::time_point now ) : started( now ) {}

        bool may_defer( float tiles_per_turn, const clock::time_point now ) const {
            // Leave slow manoeuvres alone. Cap both the time and the number
            // of skipped frames, including for extremely fast vehicles.
            const int interval = tiles_per_turn < 3 ? 1 : tiles_per_turn < 5 ? 2 :
                                 tiles_per_turn < 10 ? 3 : 5;
            return deferred + 1 < interval && now - started < std::chrono::milliseconds( 42 );
        }

        void defer() {
            ++deferred;
        }

        bool pending() const {
            return deferred != 0;
        }

        void presented( const clock::time_point now ) {
            deferred = 0;
            started = now;
        }

    private:
        int deferred = 0;
        clock::time_point started;
};

#endif // CATA_SRC_VEHICLE_REDRAW_H

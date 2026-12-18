#pragma once
// --demo: an invented Photos library for screenshots and trying the app without a phone.
// Every picture is drawn on the fly (coasts, mountains, cities, people, pets, food); the
// people, trips, memories and albums are made up. Nothing is read from or written to any device.
#include "source.h"

namespace cr {

/** A made-up iPhone or Mac library; `seed` picks which one. */
std::shared_ptr<Source> openDemo(int seed, const std::string& name, const std::string& id, bool mac);

}  // namespace cr

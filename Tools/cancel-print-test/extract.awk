# Print one part of the source under test, see Makefile. part = m0 | discard | state | m24
{ sub(/\r$/, "") }

# The branch of M0/M1/M2 that cancels a paused or held print, as the body of an if (src/GCodes/GCodes2.cpp)
part == "m0" && /^\t\t\t\telse if \(pauseState == PauseState::paused \|\| \(reprap\.GetMove\(\)\.IsFeedHoldActive/ { p = 1; sub(/else if/, "if") }
part == "m0" && p && /^\t\t\t\tbreak;/ { found = 1; exit }

# GCodes::DiscardJobReadAhead (src/GCodes/GCodes3.cpp)
part == "discard" && /^void GCodes::DiscardJobReadAhead\(\)/ { p = 1 }
part == "discard" && p && /^}/ { print; found = 1; exit }

# case GCodeState::startingCancel (src/GCodes/GCodes4.cpp)
part == "state" && /^\tcase GCodeState::startingCancel:/ && !p { p = 1 }
part == "state" && p && /^\tcase GCodeState::cancelling:/ { found = 1; exit }

# The part of M24 that decides whether the print is resumed, started or refused (src/GCodes/GCodes2.cpp)
part == "m24" && /^\t\t\t\tif \(pauseState == PauseState::pausing \|\| pauseState == PauseState::resuming\)/ { p = 1 }
part == "m24" && p && /^\t\t\t\telse$/ { found = 1; exit }

p { print }
END { if (!found) { print "part " part " not found" > "/dev/stderr"; exit 1 } }

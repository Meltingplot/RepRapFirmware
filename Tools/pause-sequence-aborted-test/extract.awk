# Copies a function of the RRF sources with a #line directive, so that the test compiles the real text and compiler messages point at the
# real source lines. Fails if a required function is missing, so a renamed function cannot silently drop out of the test.
#
#   awk -v part=aborted -f extract.awk src/GCodes/GCodes.cpp	GCodes::PauseSequenceAborted, to the "}" in column 1
#   awk -v part=report -f extract.awk src/GCodes/GCodes.cpp	GCodes::ReportPauseToSbc, to the "}" in column 1. Optional: the text from
#								before the fix of PA1 does not have it, and its PauseSequenceAborted does not call it
#
# Give the file with an absolute path.

{ sub(/\r$/, "") }		# the Windows checkout has CRLF line endings

part == "aborted" && $0 == "void GCodes::PauseSequenceAborted(GCodeBuffer& gb) noexcept" { inPart = 1; printf "#line %d \"%s\"\n", FNR, FILENAME }
part == "report" && $0 == "void GCodes::ReportPauseToSbc() noexcept" { inPart = 1; printf "#line %d \"%s\"\n", FNR, FILENAME }

inPart {
	print
	if ($0 ~ /^}/) { inPart = 0; found = 1; exit }
}

END {
	if (!found && part != "report") { print part " not found in " FILENAME > "/dev/stderr"; exit 1 }
}

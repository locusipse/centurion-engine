import std;
import etcli;

// A name that begins with a hyphen is not a valid command name; asserting its
// validity must fail compilation with a rule-specific marker.
static_assert(etcli::is_command_name(std::string_view{"--bad"}),
              "etcli name-path: malformed command name");

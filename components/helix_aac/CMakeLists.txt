# Fixed-point HE-AAC decoder (RealNetworks Helix), RPSL licensed.
# Vendored from the ESP8266Audio 2.4.1 copy this project already built against,
# so the decoder behaves exactly as the shipped firmware did (SBR included).
#
# "compat/" holds two tiny Arduino headers the fork includes; PROGMEM and
# pgm_read_* are no-ops on this chip because flash is memory-mapped.
file(GLOB HELIX_SRCS "*.c")

idf_component_register(
    SRCS ${HELIX_SRCS}
    INCLUDE_DIRS "." "compat"
)

# PUBLIC: aacdec.h is included by main as well, and it needs the same platform
# selection. ARDUINO selects the generic 32-bit MULSHIFT32 path in assembly.h and
# the matching platform in aacdec.h; the ESP8266Audio fork added it for the same job.
target_compile_definitions(${COMPONENT_LIB} PUBLIC USE_DEFAULT_STDLIB=1 ARDUINO=1)

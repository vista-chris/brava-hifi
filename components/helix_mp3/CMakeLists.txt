# Fixed-point MPEG Layer III decoder (RealNetworks Helix), RPSL licensed.
# Vendored from the ESP8266Audio 2.4.1 copy the sketch's MP3 path already used.
#
# Five helpers (GetBits, SetBitstreamPointer, CalcBitsUsed, Dequantize,
# FreeBuffers) share their names with the AAC decoder, so the copies here are
# prefixed "mp3_" to keep the two libraries linkable in one image.
file(GLOB HELIX_MP3_SRCS "*.c")

idf_component_register(
    SRCS ${HELIX_MP3_SRCS}
    INCLUDE_DIRS "." "compat"
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC USE_DEFAULT_STDLIB=1 ARDUINO=1)

# The single home for cryptographic primitives: SHA-256/384, base64,
# constant-time comparison, CSPRNG tokens and UUIDv7 generation. Wraps the
# vendored Botan amalgamation and uuidv7-h; no other target may use them
# directly (Centurion ADR-0024).
centurion_engine_add_module(crypto
  LAYER lib
  INTERFACES crypto.cppm
  SOURCES crypto.cpp
  PRIVATE_DEPS Botan::Botan Uuidv7::Uuidv7)

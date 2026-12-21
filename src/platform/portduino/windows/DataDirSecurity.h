#pragma once

#if defined(ARCH_PORTDUINO) && defined(_WIN32)

// Verifies that only SYSTEM and Administrators could have written the tree at dataDir, then
// restricts it to them. Returns false, with the reason on stderr, if anything in it is untrusted.
// The MSI runs this through --secure-data-dir before it starts the LocalSystem service.
bool windowsSecureDataDir(const char *dataDir);

#endif

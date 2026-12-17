# The Eta release these packages build against: the one place to change it.
#
# A sidecar links eta_core and uses its internal headers, so it must run on
# the core minor it was built with. find_package(Eta) accepts this 0.4.x SDK or
# a later one, and each package's eta.toml says the same:
# [compatibility] eta = ">=0.4.4, <0.5".
set(ETA_REQUIRED_VERSION 0.4.4)

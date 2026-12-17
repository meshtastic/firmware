#!/usr/bin/env bash

set -e

echo "This script requires https://jpa.kapsi.fi/nanopb/download/ version 0.4.9 to be located in the"
echo "firmware root directory if the following step fails, you should download the correct"
echo "prebuilt binaries for your computer into nanopb-0.4.9"

# protoc-gen-fieldmeta (needs Go) emits the field_metadata registry; firmware keeps only `sensitive`.
FIELDMETA_DIR="$(mktemp -d)"
trap 'rm -rf "$FIELDMETA_DIR"' EXIT
go -C protobufs/tools/protoc-gen-fieldmeta build -o "$FIELDMETA_DIR/protoc-gen-fieldmeta" .
FIELDMETA_OPTS="target=c,attributes=sensitive"
# A submodule pinned before the version stamp has neither the helper nor a plugin that accepts the parameter.
# The helper prints nothing when the submodule has no tags fetched, and the plugin then stamps an empty version.
if [ -f protobufs/scripts/protobufs-version.sh ]; then
	FIELDMETA_OPTS="$FIELDMETA_OPTS,protobufs_version=$(bash protobufs/scripts/protobufs-version.sh protobufs)"
fi

# the nanopb tool seems to require that the .options file be in the current directory!
cd protobufs
../nanopb-0.4.9/generator-bin/protoc --experimental_allow_proto3_optional \
	"--plugin=protoc-gen-fieldmeta=$FIELDMETA_DIR/protoc-gen-fieldmeta" \
	"--nanopb_out=-S.cpp -v:../src/mesh/generated/" \
	"--fieldmeta_out=$FIELDMETA_OPTS:../src/mesh/generated/" \
	-I=../protobufs meshtastic/*.proto

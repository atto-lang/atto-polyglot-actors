#!/bin/sh
# Compile and run the Java binding tests with the JDK alone (Java 22+ for FFM).
set -e
cd "$(dirname "$0")"
make -s -C ../.. images
rm -rf target/plain && mkdir -p target/plain
javac -d target/plain $(find src -name '*.java')
for test in ActorsTest NativeImagesTest; do
  java --enable-native-access=ALL-UNNAMED -Datto.root=../.. -cp target/plain io.github.attolang.actors.$test
done

#!/bin/sh
# Runs the Java receiver tests with plain javac + JUnit 4 (no Gradle, no Android SDK).
# JUNIT_DIR holds junit-4.13.2.jar and hamcrest-core-1.3.jar (Gradle's lib dir has both).
set -e
here=$(cd "$(dirname "$0")" && pwd)
JUNIT_DIR=${JUNIT_DIR:-$HOME/gradle/gradle-8.11.1/lib}
CP=$JUNIT_DIR/junit-4.13.2.jar:$JUNIT_DIR/hamcrest-core-1.3.jar
out=$(mktemp -d)
javac -d "$out" -cp "$CP" "$here"/src/main/java/csvlogger/*.java "$here"/src/test/java/csvlogger/*.java
java -Dcsvlogger.golden="$here/../tests/golden" -cp "$out:$CP" org.junit.runner.JUnitCore csvlogger.CsvLoggerTest
rm -rf "$out"

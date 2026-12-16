cmake_minimum_required(VERSION 3.15)
project(forgeprocessors Java)
find_package(Java 1.7 REQUIRED COMPONENTS Development)

include(UseJava)
set(CMAKE_JAVA_JAR_ENTRY_POINT ForgeProcessors)
set(CMAKE_JAVA_COMPILE_FLAGS -target 7 -source 7 -Xlint:deprecation -Xlint:unchecked)

add_jar(ForgeProcessors ForgeProcessors.java)
install_jar(ForgeProcessors "${JARS_DEST_DIR}")

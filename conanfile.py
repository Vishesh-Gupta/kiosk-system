from conan import ConanFile
from conan.tools.build import check_min_cppstd


class KioskRecipe(ConanFile):
    name = "kiosk"
    version = "1.0.0"
    description = "Kiosk service with gRPC and PostgreSQL"
    settings = "os", "compiler", "build_type", "arch"
    generators = "CMakeToolchain", "CMakeDeps"
    exports_sources = "src/*", "proto/*", "tests/*", "CMakeLists.txt"

    def requirements(self):
        # Pinned so every machine resolves the same protobuf (grpc accepts a
        # range). grpc pulls in abseil; libpqxx pulls in libpq.
        self.requires("grpc/1.84.0")
        self.requires("protobuf/6.33.5")
        self.requires("libpqxx/8.0.2")
        self.requires("nlohmann_json/3.12.0")
        self.requires("ftxui/7.0.3")
        self.requires("gtest/1.18.0")

    def validate(self):
        # The project and all of its dependencies (including the build tools
        # protoc and grpc_cpp_plugin) are built as C++23, so install with:
        #   -s:a compiler.cppstd=23
        check_min_cppstd(self, 23)

    def build_requirements(self):
        # protoc and grpc_cpp_plugin must run on the build machine; they come
        # from the same protobuf/grpc versions as the host libraries.
        self.tool_requires("protobuf/<host_version>")
        self.tool_requires("grpc/<host_version>")

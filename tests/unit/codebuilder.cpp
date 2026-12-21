#include <stdexcept>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <unistd.h>
static constexpr bool VERBOSE_COMPILER = true;
static const std::string DEFAULT_C_COMPILER = "riscv64-linux-gnu-gcc-14";
static const std::string DEFAULT_CXX_COMPILER = "riscv64-linux-gnu-g++-14";

std::string c_compile_command(const std::string& cc,
	const std::string& args, const std::string& outfile)
{
	return cc + " -std=c11 -x c -o " + outfile + " " + args;
}
std::string cpp_compile_command(const std::string& cxx,
	const std::string& args, const std::string& outfile)
{
	return cxx + " -std=c++17 -x c++ -o " + outfile + " " + args;
}
std::string env_with_default(const char* var, const std::string& defval) {
	std::string value = defval;
	if (const char* envval = getenv(var); envval) value = std::string(envval);
	return value;
}

std::vector<uint8_t> load_file(const std::string& filename)
{
	size_t size = 0;
	FILE* f = fopen(filename.c_str(), "rb");
	if (f == NULL) throw std::runtime_error("Could not open file: " + filename);

	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);

	std::vector<uint8_t> result(size);
	if (size != fread(result.data(), 1, size, f))
	{
		fclose(f);
		throw std::runtime_error("Error when reading from file: " + filename);
	}
	fclose(f);
	return result;
}

std::vector<uint8_t> build_and_load(
	const std::string& code, const std::string& args, bool cpp)
{
	// Concurrent CTest jobs can compile identical guests. Keep the linker
	// output private to this invocation until load_file has read it.
	struct TempFile {
		char name[32] = "/tmp/builder-XXXXXX";
		int fd = mkstemp(name);

		TempFile() {
			if (fd < 0)
				throw std::runtime_error("Unable to create temporary file");
		}
		~TempFile() {
			close(fd);
			unlink(name);
		}
	} source, binary;

	if (write(source.fd, code.data(), code.size()) != (ssize_t)code.size())
		throw std::runtime_error("Unable to write temporary source");

	const auto compiler = cpp ? env_with_default("RCXX", DEFAULT_CXX_COMPILER)
		: env_with_default("RCC", DEFAULT_C_COMPILER);
	const auto compile = cpp ? cpp_compile_command : c_compile_command;
	const auto command = compile(compiler, args + " " + source.name + " -lm", binary.name);
	if constexpr (VERBOSE_COMPILER) {
		printf("Command: %s\n", command.c_str());
	}
	if (std::system(command.c_str()) != 0)
		throw std::runtime_error("Unable to compile code");

	return load_file(binary.name);
}

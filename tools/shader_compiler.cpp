#include <d3dcompiler.h>

#include <cstdio>
#include <vector>

namespace {

bool ReadFile(const char* path, std::vector<unsigned char>& bytes) noexcept
{
    FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") != 0 || file == nullptr) return false;

    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    const long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }

    bytes.resize(static_cast<std::size_t>(size));
    const bool read = bytes.empty() ||
        fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
    fclose(file);
    return read;
}

bool WriteHeader(
    const char* path, const char* variable, ID3DBlob* bytecode) noexcept
{
    FILE* file = nullptr;
    if (fopen_s(&file, path, "wb") != 0 || file == nullptr) return false;

    fprintf(file, "#pragma once\n\nstatic constexpr unsigned char %s[] = {\n", variable);
    const auto* bytes = static_cast<const unsigned char*>(bytecode->GetBufferPointer());
    for (std::size_t index = 0; index < bytecode->GetBufferSize(); ++index) {
        if (index % 12 == 0) fputs("    ", file);
        fprintf(file, "0x%02x", bytes[index]);
        if (index + 1 != bytecode->GetBufferSize()) fputs(", ", file);
        if (index % 12 == 11 || index + 1 == bytecode->GetBufferSize()) fputc('\n', file);
    }
    fputs("};\n", file);
    return fclose(file) == 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 6) {
        fputs("usage: shader_compiler <source> <entry> <profile> <output> <variable>\n", stderr);
        return 2;
    }

    std::vector<unsigned char> source;
    if (!ReadFile(argv[1], source)) {
        fprintf(stderr, "error: cannot read shader source: %s\n", argv[1]);
        return 1;
    }

    ID3DBlob* bytecode = nullptr;
    ID3DBlob* diagnostics = nullptr;
    const HRESULT result = D3DCompile(
        source.data(), source.size(), argv[1], nullptr, nullptr, argv[2], argv[3],
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL1 |
            D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0, &bytecode, &diagnostics);
    if (diagnostics != nullptr) {
        fwrite(diagnostics->GetBufferPointer(), 1, diagnostics->GetBufferSize(), stderr);
        diagnostics->Release();
    }
    if (FAILED(result) || bytecode == nullptr) {
        fprintf(stderr, "error: D3DCompile failed (0x%08lx)\n", result);
        return 1;
    }

    const bool written = WriteHeader(argv[4], argv[5], bytecode);
    bytecode->Release();
    if (!written) {
        fprintf(stderr, "error: cannot write shader header: %s\n", argv[4]);
        return 1;
    }
    return 0;
}

#pragma once
// What port_ini.cpp answers from their parsed ini sections: a section's folder, a file's namespace, every file, the
// file a [CustomShader]'s pixel shader came from. The text of the sections is there from PortSectionsRead, when a reload
// is over, until PortReleaseSections; after that, only what says so below is still answered.
#include <functional>
#include <string>
#include <vector>

class CustomShader;

void PortSectionsRead();
void PortReleaseSections();

// ---- At any time ----

// Only unconditional preview flags. A UI-hiding mod can use the same VS for handling=skip.
std::vector<std::wstring> PortMenuPreviewObservers();
std::wstring PortHideUiNamespace();

bool PortIniNamespace(const wchar_t* abs_ini_path, std::wstring* ret);
void PortForEachIniFile(const std::function<void(const std::wstring& rel_path, const std::wstring& ns)>& cb);
// Whether a [TextureOverride] section has a condition on the bound vs, ps or cs.
bool PortReadsPipelineState(const std::wstring& section);
// The HLSL file the [CustomShader] whose pixel shader is `ps` compiled it from, found as CustomShader::compile finds
// it; false when no [CustomShader] has that pixel shader.
bool PortCustomPixelShaderFile(const void* ps, std::wstring* ret);
// The same file for the [CustomShader] `cs`; false when it has no `ps`.
bool PortCustomShaderPsFile(const CustomShader* cs, std::wstring* ret);

// ---- While the text is there ----

bool PortSectionFolder(const wchar_t* section, std::wstring* ret);

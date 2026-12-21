#pragma once

#include <string>

struct ID3D11DeviceContext;
class RmlRenderInterfaceD3D11;
namespace Rml {
    class Context;
    class ElementDocument;
}

namespace RecapExport {
    // Call after EndFrame, with the current selection and comparison bound to the document.
    bool Save(Rml::Context& context, RmlRenderInterfaceD3D11& renderer, Rml::ElementDocument& insights,
              ID3D11DeviceContext* deviceContext, const std::wstring& path, std::string& error);
}

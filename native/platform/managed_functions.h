#pragma once

// O renderer só precisa resolver pontos de entrada [UnmanagedCallersOnly] do
// C# (extração da cena, leitura de material, preenchimento das instâncias).
// No Android quem resolve é o DotNetHost (hostfxr + runtime vendorizado); no
// Windows, o mesmo fluxo de hostfxr; numa bancada sem C#, nenhum (o renderer
// segue pelos caminhos de pré-visualização e cena vazia).

namespace ae::platform {

class ManagedFunctions {
public:
  virtual ~ManagedFunctions() = default;
  virtual bool isReady() const = 0;
  virtual void *getManagedFunctionPointer(const char *typeName, const char *methodName) = 0;
};

} // namespace ae::platform

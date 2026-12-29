#pragma once
#include <string>

namespace Rml {
using String = std::string;
class Element {};
class Event {};
enum class EventId : int { Invalid = 0 };
class EventListener {
public:
    virtual ~EventListener() = default;
    virtual void ProcessEvent(Event&) {}
    virtual void OnAttach(Element*) {}
    virtual void OnDetach(Element*) {}
};
} // namespace Rml

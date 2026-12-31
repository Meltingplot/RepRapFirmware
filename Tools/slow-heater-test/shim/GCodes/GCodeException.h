#pragma once
struct GCodeException { template<class... Args> GCodeException(Args...) noexcept { } };

# C++20 structured bindings enumerate a complete aggregate, but do not yet support packs.
# Generate just the arity dispatch, never a list of fields or offsets for a model.
set(bindings "")
set(cases "")
foreach(n RANGE 1 64)
  list(APPEND bindings "f${n}")
  list(JOIN bindings ", " names)
  string(APPEND cases
    "else if constexpr (N == ${n}) { auto& [${names}] = object; visit(${names}); }\n")
endforeach()
file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/generated/ninfer_price_fields.inl"
  CONTENT "${cases}else { static_assert(N <= 64, \"unsupported price profile arity\"); }\n")

ninfer_add_test(ninfer_sampling_masked_finite_winner_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/masked_key.cpp" LIBRARIES CUDA::cudart)
ninfer_add_test(ninfer_sampling_tiny_temperature_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/tiny_temperature.cpp" LIBRARIES CUDA::cudart)
ninfer_add_test(ninfer_sampling_empty_proposal_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/empty_proposal.cpp" LIBRARIES CUDA::cudart)

ninfer_add_op_test(ninfer_sampling_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/main.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/numerical_failure.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/verification_width.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/vocabulary.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/vocabulary_sparse.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/candidate_selector.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/gathered_selector.cpp"
  LIBRARIES ninfer_ops)

foreach(case IN ITEMS sample verify dflash2)
  add_test(NAME ninfer_sampling_numerical_failure_${case}_test
    COMMAND ninfer_sampling_test --case numerical-failure/${case})
  set_tests_properties(ninfer_sampling_numerical_failure_${case}_test PROPERTIES
    SKIP_RETURN_CODE 77 LABELS "gpu" TIMEOUT 30)
endforeach()

ninfer_add_op_test(ninfer_markov_head_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/markov_head.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/markov_head_fixture.cu"
  LIBRARIES ninfer_ops)

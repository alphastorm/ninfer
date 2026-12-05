# syntax=docker/dockerfile:1

FROM nvidia/cuda:13.1.2-devel-ubuntu24.04 AS build-env

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        ccache \
        cmake \
        git \
        libavcodec-dev \
        libavformat-dev \
        libavutil-dev \
        libcurl4-openssl-dev \
        libhwloc-dev \
        libjpeg-dev \
        libswscale-dev \
        liburing-dev \
        ninja-build \
        pkg-config \
        python3 \
        python3-jinja2 \
        python3-jsonschema \
    && rm -rf /var/lib/apt/lists/*

# Do not put the build-only driver stub on the runtime loader path.
RUN mkdir -p /opt/ninfer-driver-stub \
    && ln -s /usr/local/cuda/lib64/stubs/libcuda.so /opt/ninfer-driver-stub/libcuda.so.1

FROM build-env AS build

ARG NINFER_BUILD_PROFILE=rtx5090
ARG NINFER_UPSTREAM_BASE_SHA
ARG NINFER_PATCH_STACK_SHA
ENV LD_LIBRARY_PATH=/opt/ninfer-driver-stub

WORKDIR /src
COPY . .

RUN cmake --preset rtx5090-release -B /build \
        -DPython3_EXECUTABLE=/usr/bin/python3 \
        -DCMAKE_C_COMPILER_LAUNCHER=ccache \
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
        -DCMAKE_CUDA_COMPILER_LAUNCHER=ccache \
        -DNINFER_BUILD_PROFILE="${NINFER_BUILD_PROFILE}" \
        -DNINFER_PATCH_STACK_SHA="${NINFER_PATCH_STACK_SHA:-auto}" \
        ${NINFER_UPSTREAM_BASE_SHA:+-DNINFER_UPSTREAM_BASE_SHA="$NINFER_UPSTREAM_BASE_SHA"} \
    && cmake --build /build --parallel --target ninfer ninfer-serve

FROM nvidia/cuda:13.1.2-runtime-ubuntu24.04 AS runtime-base

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        ca-certificates \
        libavcodec60 \
        libavformat60 \
        libavutil58 \
        libcurl4t64 \
        libhwloc15 \
        libjpeg-turbo8 \
        libswscale7 \
        liburing2 \
    && rm -rf /var/lib/apt/lists/*

FROM runtime-base AS runtime

ARG NINFER_BUILD_PROFILE=rtx5090
ARG NINFER_PATCH_STACK_SHA
LABEL org.opencontainers.image.source="https://github.com/alphastorm/ninfer" \
      org.opencontainers.image.revision="${NINFER_PATCH_STACK_SHA}" \
      org.ninfer.build-profile="${NINFER_BUILD_PROFILE}"

COPY --from=build /build/apps/ninfer /usr/local/bin/ninfer
COPY --from=build /build/apps/ninfer-serve /usr/local/bin/ninfer-serve
COPY --from=build /build/lib/libninfer*.so /usr/local/lib/
RUN ldconfig

WORKDIR /workspace
EXPOSE 8080
STOPSIGNAL SIGTERM

CMD ["ninfer-serve", "--help"]

#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="${IMAGE_TAG:-daqiri:local}"
BASE_TARGET="${BASE_TARGET:-dpdk}"
BASE_IMAGE="${BASE_IMAGE:-cuda}"
# Default only when unset; an explicitly empty string is the supported
# PCIe/socket-only build with no optional Ethernet engines.
DAQIRI_ENGINE="${DAQIRI_ENGINE-dpdk ibverbs}"
# Docker treats an empty build-arg inconsistently when an ARG has a Dockerfile
# default.  Use a private sentinel so a PCIe/socket-only build can reliably
# request an empty CMake DAQIRI_ENGINE value.
DAQIRI_DOCKER_ENGINE="${DAQIRI_ENGINE}"
if [[ -z "${DAQIRI_DOCKER_ENGINE}" ]]; then
  DAQIRI_DOCKER_ENGINE="__daqiri_no_optional_engines__"
fi
DAQIRI_BUILD_PYTHON="${DAQIRI_BUILD_PYTHON:-OFF}"
DAQIRI_ENABLE_S3="${DAQIRI_ENABLE_S3:-OFF}"
DAQIRI_ENABLE_PCIE="${DAQIRI_ENABLE_PCIE:-OFF}"
BUILD_SHARED_LIBS="${BUILD_SHARED_LIBS:-ON}"
DAQIRI_ENABLE_OTEL_METRICS="${DAQIRI_ENABLE_OTEL_METRICS:-OFF}"
AWS_SDK_CPP_VERSION="${AWS_SDK_CPP_VERSION:-1.11.822}"

if [[ -z "${DAQIRI_OS_BASE_IMAGE:-}" ]]; then
  case "${BASE_IMAGE}" in
    cuda)
      CUDA_VERSION="${CUDA_VERSION:-13.1.0}"
      UBUNTU_VERSION="${UBUNTU_VERSION:-ubuntu24.04}"
      DAQIRI_OS_BASE_IMAGE="nvcr.io/nvidia/cuda:${CUDA_VERSION}-devel-${UBUNTU_VERSION}"
      ;;
    torch)
      DAQIRI_OS_BASE_IMAGE="nvcr.io/nvidia/pytorch:26.01-py3"
      ;;
    *)
      echo "ERROR: invalid BASE_IMAGE='${BASE_IMAGE}'. Choose from: cuda, torch" >&2
      exit 1
      ;;
  esac
fi

echo "Building ${IMAGE_TAG} on ${DAQIRI_OS_BASE_IMAGE} (target ${BASE_TARGET})"

docker build \
  --target runtime \
  --build-arg DAQIRI_BASE_TARGET="${BASE_TARGET}" \
  --build-arg DAQIRI_OS_BASE_IMAGE="${DAQIRI_OS_BASE_IMAGE}" \
  --build-arg DAQIRI_ENGINE="${DAQIRI_DOCKER_ENGINE}" \
  --build-arg DAQIRI_BUILD_PYTHON="${DAQIRI_BUILD_PYTHON}" \
  --build-arg DAQIRI_ENABLE_S3="${DAQIRI_ENABLE_S3}" \
  --build-arg DAQIRI_ENABLE_PCIE="${DAQIRI_ENABLE_PCIE}" \
  --build-arg BUILD_SHARED_LIBS="${BUILD_SHARED_LIBS}" \
  --build-arg DAQIRI_ENABLE_OTEL_METRICS="${DAQIRI_ENABLE_OTEL_METRICS}" \
  --build-arg AWS_SDK_CPP_VERSION="${AWS_SDK_CPP_VERSION}" \
  -t "${IMAGE_TAG}" \
  .

echo "Built ${IMAGE_TAG}"

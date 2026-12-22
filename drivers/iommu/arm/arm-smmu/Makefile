# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_QCOM_IOMMU) += qcom_iommu.o
obj-$(CONFIG_ARM_SMMU) += arm_smmu.o
arm_smmu-objs += arm-smmu.o arm-smmu-impl.o arm-smmu-nvidia.o
arm_smmu-$(CONFIG_ARM_SMMU_QCOM) += arm-smmu-qcom.o
arm_smmu-$(CONFIG_ARM_SMMU_QCOM_DEBUG) += arm-smmu-qcom-debug.o
arm_smmu-$(CONFIG_ARM_SMMU_PKVM) += arm-smmu-pkvm.o

obj-$(CONFIG_ARM_SMMU_PKVM_KUNIT_TEST) += arm_smmu_pkvm_test.o
arm_smmu_pkvm_test-y := arm-smmu-pkvm-test.o arm-smmu-pkvm-test.dtbo.o

# The test overlay holds malformed iommus on purpose (no-cells, short).
DTC_FLAGS_arm-smmu-pkvm-test += -Wno-iommus_property

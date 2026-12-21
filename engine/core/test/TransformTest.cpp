//
// Created by Zach Lee on 2022/3/5.
//

#include <core/math/Transform.h>
#include <gtest/gtest.h>
#include <string>

using namespace sky;

TEST(TransformTest, BasicTest)
{
    Transform trans   = {};
    trans.translation = Vector3(1.f, 0.f, 0.f);
    trans.rotation    = Quaternion(30.f / 180.f * 3.1415926f, Vector3(0.f, 1.f, 0.f));

    Transform inverse = trans.GetInverse();
    Transform result  = trans * inverse;

    // A * inverse is identity up to floating point error (~1e-9 on the
    // near-zero components); ULP-based ASSERT_FLOAT_EQ is too strict near 0.
    ASSERT_NEAR(result.rotation.w, 1.f, 1e-5f);
    ASSERT_NEAR(result.rotation.x, 0.f, 1e-5f);
    ASSERT_NEAR(result.rotation.y, 0.f, 1e-5f);
    ASSERT_NEAR(result.rotation.z, 0.f, 1e-5f);
}

TEST(TransformTest, MatrixTest)
{
    Vector3 axis = Vector3(0.3f, 0.7f, 0.2f);
    axis.Normalize();

    Transform trans   = {};
    trans.translation = Vector3(0.5f, 0.9f, 1.3f);
    trans.scale       = Vector3(0.5f, 1.f, 2.f);
    trans.rotation    = Quaternion(30.f / 180.f * 3.1415926f, axis);

    Matrix4   matrix = trans.ToMatrix();
    EXPECT_NEAR(matrix[3][0], trans.translation.x, 1e-5f);
    EXPECT_NEAR(matrix[3][1], trans.translation.y, 1e-5f);
    EXPECT_NEAR(matrix[3][2], trans.translation.z, 1e-5f);
}

TEST(TransformTest, NonUniformScaleAndShearDetection)
{
    Transform uniformParent;
    uniformParent.scale = Vector3(3.f, 3.f, 3.f);
    EXPECT_FALSE(uniformParent.HasNonUniformScale());

    Transform uniformNegParent;
    uniformNegParent.scale = Vector3(-2.f, -2.f, -2.f);
    EXPECT_FALSE(uniformNegParent.HasNonUniformScale());

    Transform rotatedChild;
    rotatedChild.rotation = Quaternion(0.5f * PI, Vector3(0.f, 1.f, 0.f));
    EXPECT_FALSE(Transform::WouldShear(uniformParent, rotatedChild));
    EXPECT_FALSE(Transform::WouldShear(uniformNegParent, rotatedChild));

    Transform nonUniformParent;
    nonUniformParent.scale = Vector3(2.f, 1.f, 1.f);
    EXPECT_TRUE(nonUniformParent.HasNonUniformScale());

    Transform identityChild;
    EXPECT_FALSE(Transform::WouldShear(nonUniformParent, identityChild));

    // Negated or unnormalized identity quaternions represent zero rotation and must not trigger shear.
    Transform negIdentityChild;
    negIdentityChild.rotation = Quaternion(-1.f, 0.f, 0.f, 0.f);
    EXPECT_FALSE(Transform::WouldShear(nonUniformParent, negIdentityChild));

    Transform unnormalizedIdentityChild;
    unnormalizedIdentityChild.rotation = Quaternion(2.f, 0.f, 0.f, 0.f);
    EXPECT_FALSE(Transform::WouldShear(nonUniformParent, unnormalizedIdentityChild));

    // Rotation solely around the unique X axis commutes with diag(2, 1, 1).
    Transform rotXChild;
    rotXChild.rotation = Quaternion(0.25f * PI, Vector3(1.f, 0.f, 0.f));
    EXPECT_FALSE(Transform::WouldShear(nonUniformParent, rotXChild));

    // Rotation mixing unequal scale axes (X and Z) fails to commute with diag(2, 1, 1).
    EXPECT_TRUE(Transform::WouldShear(nonUniformParent, rotatedChild));

    Transform rot45Child;
    rot45Child.rotation = Quaternion(0.25f * PI, Vector3(0.f, 1.f, 0.f));
    EXPECT_TRUE(Transform::WouldShear(nonUniformParent, rot45Child));

    Transform reflectionParent;
    reflectionParent.scale = Vector3(-1.f, 1.f, 1.f);
    EXPECT_TRUE(Transform::WouldShear(reflectionParent, rotatedChild));
}

TEST(TransformTest, ExactAffineMatrixCompositionPreservesShear)
{
    Transform parent;
    parent.scale = Vector3(2.f, 1.f, 1.f);

    // 90-degree Y rotation: local X -> (0,0,-1) (scaled by Sz=1), local Z -> (1,0,0) (scaled by Sx=2).
    Transform child90;
    child90.rotation = Quaternion(0.5f * PI, Vector3(0.f, 1.f, 0.f));

    const Matrix4 exact90 = parent.ToMatrix() * child90.ToMatrix();
    const Vector4 xImg    = exact90 * Vector4(1.f, 0.f, 0.f, 1.f);
    const Vector4 zImg    = exact90 * Vector4(0.f, 0.f, 1.f, 1.f);
    EXPECT_NEAR(xImg.x, 0.f, 1e-5f);
    EXPECT_NEAR(xImg.y, 0.f, 1e-5f);
    EXPECT_NEAR(xImg.z, -1.f, 1e-5f);
    EXPECT_NEAR(zImg.x, 2.f, 1e-5f);
    EXPECT_NEAR(zImg.y, 0.f, 1e-5f);
    EXPECT_NEAR(zImg.z, 0.f, 1e-5f);

    // 45-degree Y rotation under non-uniform scale creates non-orthogonal basis columns (true shear).
    Transform child45;
    child45.rotation        = Quaternion(0.25f * PI, Vector3(0.f, 1.f, 0.f));
    const Matrix4 exact45   = parent.ToMatrix() * child45.ToMatrix();
    const float   col0Dot2  = exact45[0].x * exact45[2].x + exact45[0].y * exact45[2].y + exact45[0].z * exact45[2].z;
    EXPECT_GT(std::fabs(col0Dot2), 0.5f);

    const Matrix4 trs45     = (parent * child45).ToMatrix();
    const float   trsDot02  = trs45[0].x * trs45[2].x + trs45[0].y * trs45[2].y + trs45[0].z * trs45[2].z;
    EXPECT_NEAR(trsDot02, 0.f, 1e-5f);
}

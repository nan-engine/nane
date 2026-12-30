#include "jolt_simulation.hpp"
#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/SoftBody/SoftBodyCreationSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyMotionProperties.h>
#include <Jolt/Physics/SoftBody/SoftBodySharedSettings.h>
#include <Jolt/Compute/CPU/ComputeSystemCPU.h>
#include <Jolt/Compute/CPU/ComputeBufferCPU.h>
#include <Jolt/Compute/ComputeQueue.h>
#include <Jolt/Physics/Hair/Hair.h>
#include <Jolt/Physics/Hair/HairSettings.h>
#include <Jolt/Physics/Hair/HairShaders.h>
#include <Jolt/Shaders/HairWrapper.h>
#include "jolt_card_queue.hpp"
#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace nane {
namespace {

struct Registration {
    std::unique_ptr<JPH::Factory> factory;
    Registration() {
        JPH::RegisterDefaultAllocator();
        factory = std::make_unique<JPH::Factory>();
        JPH::Factory::sInstance = factory.get();
        JPH::RegisterTypes();
    }
    ~Registration() {
        JPH::UnregisterTypes();
        JPH::Factory::sInstance = nullptr;
    }
};

void ensure_registered() {
    static const Registration registration;
}

JPH::Vec3 vec(glm::vec3 p) { return {p.x, p.y, p.z}; }
glm::vec3 from(JPH::Vec3 p) { return {p.GetX(), p.GetY(), p.GetZ()}; }
bool finite(glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
JPH::Vec3 vector3(NaneVector3 v) { return {v.x, v.y, v.z}; }
NaneVector3 pack(JPH::Vec3 v) { return {v.GetX(), v.GetY(), v.GetZ()}; }

bool valid_state(const NaneRigidBodyState& state, float max_linear, float max_angular, JPH::Quat& rotation) {
    const auto q = state.rotation;
    const JPH::Quat raw(q.x, q.y, q.z, q.w);
    // Jolt asserts on over-limit initial velocities and clamps subsequent writes.
    // Reject both consistently before touching the body.
    if (!std::isnormal(raw.LengthSq()) || !std::isfinite(vector3(state.position).LengthSq()) ||
        !(vector3(state.linear_velocity).Length() <= max_linear) ||
        !(vector3(state.angular_velocity).Length() <= max_angular)) return false;
    rotation = raw.Normalized();
    return true;
}

struct World {
    JPH::BroadPhaseLayerInterfaceTable broad{1, 1};
    JPH::ObjectLayerPairFilterTable pairs{1};
    std::optional<JPH::ObjectVsBroadPhaseLayerFilterTable> filter;
    JPH::PhysicsSystem system;
    explicit World(unsigned capacity) {
        pairs.EnableCollision(0, 0);
        filter.emplace(broad, 1, pairs, 1);
        system.Init(capacity, 0, capacity * 4, capacity * 4, broad, *filter, pairs);
    }
};

template<class T> JPH::Ref<T> make_reference() {
    auto object = std::make_unique<T>();
    return JPH::Ref<T>(object.release());
}
}

struct JoltSimulation::Impl {
    World world{1024};
    JPH::TempAllocatorImpl scratch{std::size_t{8} * 1024 * 1024};
    JPH::JobSystemSingleThreaded jobs{JPH::cMaxPhysicsJobs};
    double accumulator = 0;
    // Jolt recycles its eight-bit sequence number. Keep a wider generation in
    // the body itself to reject stale handles even after repeated slot reuse.
    std::uint32_t next_generation = 1;
    const JPH::Body* lookup(std::uint64_t id) const {
        const auto raw = static_cast<std::uint32_t>(id);
        const auto generation = id >> 32;
        if (!generation || (raw & JPH::BodyID::cBroadPhaseBit)) return nullptr;
        const auto* body = world.system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(raw));
        return body && body->GetUserData() == generation ? body : nullptr;
    }
};

JoltSimulation::JoltSimulation() { ensure_registered(); impl_ = std::make_unique<Impl>(); }
JoltSimulation::~JoltSimulation() = default;

JoltSimulation::Body JoltSimulation::add_static_box(glm::vec3 p, glm::vec3 half) {
    if (!finite(p) || !finite(half) || glm::any(glm::lessThanEqual(half, glm::vec3(0)))) return invalid;
    JPH::BoxShapeSettings shape(vec(half), 0);
    shape.SetEmbedded();
    JPH::BodyCreationSettings body(&shape, vec(p), JPH::Quat::sIdentity(), JPH::EMotionType::Static, 0);
    return impl_->world.system.GetBodyInterface().CreateAndAddBody(body, JPH::EActivation::DontActivate).GetIndexAndSequenceNumber();
}

JoltSimulation::Body JoltSimulation::add_ball(glm::vec3 p, float r, glm::vec3 velocity) {
    if (!finite(p) || !(r > 0) || !std::isfinite(r) || !finite(velocity)) return invalid;
    JPH::SphereShapeSettings shape(r);
    shape.SetEmbedded();
    JPH::BodyCreationSettings body(&shape, vec(p), JPH::Quat::sIdentity(), JPH::EMotionType::Dynamic, 0);
    body.mLinearVelocity = vec(velocity);
    body.mRestitution = 0.68f;
    body.mMotionQuality = JPH::EMotionQuality::LinearCast;
    return impl_->world.system.GetBodyInterface().CreateAndAddBody(body, JPH::EActivation::Activate).GetIndexAndSequenceNumber();
}

JoltSimulation::Body JoltSimulation::add_curtain(glm::vec3 p, unsigned nx, unsigned ny, float spacing) {
    if (!finite(p) || nx < 2 || ny < 2 || nx > 64 || ny > 64 || !(spacing > 0) || !std::isfinite(spacing)) return invalid;
    auto mesh = make_reference<JPH::SoftBodySharedSettings>();
    for (unsigned y = 0; y < ny; ++y) for (unsigned x = 0; x < nx; ++x) {
        mesh->mVertices.emplace_back(JPH::Float3(x * spacing, -float(y) * spacing, 0),
            JPH::Float3(0, 0, 0), y == 0 ? 0.0f : 1.0f);
        if (x && y) {
            const unsigned i = y * nx + x;
            mesh->AddFace({i - nx - 1, i - 1, i});
            mesh->AddFace({i - nx - 1, i, i - nx});
        }
    }
    JPH::SoftBodySharedSettings::VertexAttributes material(0.000002f, 0.000002f, 0.0008f);
    mesh->CreateConstraints(&material, 1);
    mesh->Optimize();
    JPH::SoftBodyCreationSettings body(mesh, vec(p), JPH::Quat::sIdentity(), JPH::ObjectLayer{0});
    body.mUpdatePosition = false;
    body.mFacesDoubleSided = true;
    body.mVertexRadius = std::min(0.025f, spacing * 0.1f);
    return impl_->world.system.GetBodyInterface().CreateAndAddSoftBody(body, JPH::EActivation::Activate).GetIndexAndSequenceNumber();
}

bool JoltSimulation::launch(Body id, glm::vec3 p, glm::vec3 velocity) {
    glm::vec3 previous{};
    if (!finite(p) || !finite(velocity) || !position(id, previous)) return false;
    auto& system = impl_->world.system;
    const JPH::BodyID body(id);
    if (!system.GetBodyLockInterfaceNoLock().TryGetBody(body)->IsDynamic() ||
        system.GetBodyLockInterfaceNoLock().TryGetBody(body)->IsSoftBody()) return false;
    auto& api = system.GetBodyInterface();
    api.SetPositionRotationAndVelocity(body, vec(p), JPH::Quat::sIdentity(), vec(velocity), JPH::Vec3::sZero());
    api.ActivateBody(body);
    return true;
}

bool JoltSimulation::advance(float seconds) {
    if (!(seconds >= 0) || !std::isfinite(seconds)) return false;
    constexpr double fixed_step = 1.0 / 120.0;
    impl_->accumulator = std::min(impl_->accumulator + seconds, 8 * fixed_step);
    while (impl_->accumulator >= fixed_step) {
        impl_->accumulator -= fixed_step;
        if (!step(static_cast<float>(fixed_step))) return false;
    }
    return true;
}

bool JoltSimulation::step(float seconds) {
    return seconds > 0 && std::isnormal(seconds) &&
        impl_->world.system.Update(seconds, 1, &impl_->scratch, &impl_->jobs) == JPH::EPhysicsUpdateError::None;
}

bool JoltSimulation::set_gravity(NaneVector3 acceleration) {
    const auto gravity = vector3(acceleration);
    if (!std::isfinite(gravity.LengthSq())) return false;
    impl_->world.system.SetGravity(gravity);
    return true;
}

std::uint64_t JoltSimulation::add_box(const NaneDynamicBox& box) {
    static_assert(NANE_DOF_TRANSLATION_X == unsigned(JPH::EAllowedDOFs::TranslationX) &&
                  NANE_DOF_TRANSLATION_Y == unsigned(JPH::EAllowedDOFs::TranslationY) &&
                  NANE_DOF_TRANSLATION_Z == unsigned(JPH::EAllowedDOFs::TranslationZ) &&
                  NANE_DOF_ROTATION_X == unsigned(JPH::EAllowedDOFs::RotationX) &&
                  NANE_DOF_ROTATION_Y == unsigned(JPH::EAllowedDOFs::RotationY) &&
                  NANE_DOF_ROTATION_Z == unsigned(JPH::EAllowedDOFs::RotationZ));
    const auto half = vector3(box.half_extent);
    if (impl_->next_generation == 0 || !box.allowed_dofs || box.allowed_dofs > NANE_DOF_ALL ||
        !(half.ReduceMin() > 0) || !std::isfinite(half.LengthSq()) ||
        !(box.mass > 0) || !std::isnormal(box.mass) ||
        !(box.friction >= 0) || !std::isfinite(box.friction * box.friction) ||
        !(box.restitution >= 0 && box.restitution <= 1)) return UINT64_MAX;

    JPH::BoxShapeSettings shape(half, 0);
    shape.SetEmbedded();
    JPH::BodyCreationSettings body(&shape, vector3(box.state.position), JPH::Quat::sIdentity(),
                                   JPH::EMotionType::Dynamic, 0);
    if (!valid_state(box.state, body.mMaxLinearVelocity, body.mMaxAngularVelocity, body.mRotation)) return UINT64_MAX;
    body.mLinearVelocity = vector3(box.state.linear_velocity);
    body.mAngularVelocity = vector3(box.state.angular_velocity);
    body.mAllowedDOFs = static_cast<JPH::EAllowedDOFs>(box.allowed_dofs);
    body.mFriction = box.friction;
    body.mRestitution = box.restitution;
    body.mMotionQuality = box.ccd ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete;
    body.mLinearDamping = body.mAngularDamping = 0;
    body.mAllowSleeping = false;
    body.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
    body.mMassPropertiesOverride.mMass = box.mass;
    const auto moment = [mass = box.mass](float override_value, float a, float b) {
        return override_value != 0 ? override_value : (a * a + b * b) * (mass / 3.0f);
    };
    const JPH::Vec3 inertia(moment(box.inertia.x, half.GetY(), half.GetZ()),
                            moment(box.inertia.y, half.GetX(), half.GetZ()),
                            moment(box.inertia.z, half.GetX(), half.GetY()));
    if (!std::isfinite(inertia.LengthSq()) ||
        !(inertia.ReduceMin() > 0) || !std::isnormal(inertia.ReduceMin())) return UINT64_MAX;
    // Jolt's eigensolver substitutes a sphere for small tensors. The box axes
    // are already principal axes, so set the exact diagonal before activation.
    body.mMassPropertiesOverride.mInertia = JPH::Mat44::sIdentity();
    body.mUserData = impl_->next_generation;
    auto& api = impl_->world.system.GetBodyInterface();
    auto* created = api.CreateBody(body); // observer, owned by the world's body manager
    if (!created) return UINT64_MAX;
    if (box.allowed_dofs & (NANE_DOF_ROTATION_X | NANE_DOF_ROTATION_Y | NANE_DOF_ROTATION_Z))
        created->GetMotionProperties()->SetInverseInertia(inertia.Reciprocal(), JPH::Quat::sIdentity());
    const auto id = created->GetID();
    api.AddBody(id, JPH::EActivation::Activate);
    ++impl_->next_generation;
    return (body.mUserData << 32) | id.GetIndexAndSequenceNumber();
}

bool JoltSimulation::remove(std::uint64_t id) {
    const auto* body = impl_->lookup(id);
    if (!body) return false;
    const auto key = body->GetID();
    auto& api = impl_->world.system.GetBodyInterface();
    api.RemoveBody(key);
    api.DestroyBody(key);
    return true;
}

bool JoltSimulation::set_state(std::uint64_t id, const NaneRigidBodyState& state) {
    const auto* body = impl_->lookup(id);
    if (!body) return false;
    const auto& motion = *body->GetMotionProperties();
    JPH::Quat rotation;
    if (!valid_state(state, motion.GetMaxLinearVelocity(), motion.GetMaxAngularVelocity(), rotation)) return false;
    impl_->world.system.GetBodyInterface().SetPositionRotationAndVelocity(body->GetID(), vector3(state.position),
        rotation, vector3(state.linear_velocity), vector3(state.angular_velocity));
    return true;
}

bool JoltSimulation::get_state(std::uint64_t id, NaneRigidBodyState& state) const {
    const auto* body = impl_->lookup(id);
    if (!body) return false;
    const auto q = body->GetRotation();
    state = {pack(body->GetPosition()), {q.GetX(), q.GetY(), q.GetZ(), q.GetW()},
             pack(body->GetLinearVelocity()), pack(body->GetAngularVelocity())};
    return true;
}

bool JoltSimulation::position(Body id, glm::vec3& result) const noexcept {
    if ((id & JPH::BodyID::cBroadPhaseBit) != 0) return false;
    auto* body = impl_->world.system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(id));
    if (!body) return false;
    result = from(body->GetPosition());
    return true;
}

bool JoltSimulation::cloth_vertices(Body id, std::span<NaneVector3> out) const noexcept {
    if ((id & JPH::BodyID::cBroadPhaseBit) != 0) return false;
    auto* body = impl_->world.system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(id));
    if (!body || !body->IsSoftBody()) return false;
    const auto& verts = static_cast<const JPH::SoftBodyMotionProperties*>(body->GetMotionProperties())->GetVertices();
    if (verts.size() != out.size()) return false;
    const auto transform = body->GetCenterOfMassTransform();
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto p = from(transform * verts[i].mPosition);
        out[i] = {p.x, p.y, p.z};
    }
    return true;
}

struct JoltCardHair::Impl {
    // Card skinning already consumes a CPU bone palette. For three guides the
    // CPU compute backend gives us those offsets without a GPU readback.
    World world{4};
    JPH::ComputeSystemCPU compute;
    JPH::HairShaders shaders;
    CardHairQueue queue;
    JPH::HairSettings settings;
    std::unique_ptr<JPH::Hair> hair;
    std::array<HairGuide, 3> guides;
    std::array<glm::vec3, 3> offsets{};
    glm::vec3 previous_head{};
    bool first = true;
    double accumulator = 0;

    explicit Impl(const std::array<HairGuide, 3>& source) : guides(source) {
        settings.SetEmbedded();
        JPH::HairRegisterShaders(&compute);
        shaders.Init(&compute);
        queue.prepare(shaders);
        settings.mGridSize = JPH::UVec4(4, 4, 4, 0);
        settings.mNumIterationsPerSecond = 120;
        JPH::HairSettings::Material material;
        material.mEnableCollision = false;
        material.mGridVelocityFactor = {0, 0};
        material.mSimulationStrandsFraction = 1.0f;
        material.mGlobalPose = {0.18f, 0.055f};
        settings.mMaterials.push_back(material);
        settings.mScalpInverseBindPose.push_back(JPH::Mat44::sIdentity());
        settings.mScalpNumSkinWeightsPerVertex = 1;
        JPH::Array<JPH::HairSettings::SVertex> vertices;
        JPH::Array<JPH::HairSettings::SStrand> strands;
        for (unsigned i = 0; i < guides.size(); ++i) {
            const auto& guide = guides[i];
            if (!finite(guide.root) || !finite(guide.tip) || glm::length(guide.tip - guide.root) < 0.001f)
                throw std::invalid_argument("Invalid Jolt hair guide");
            // A small rigid scalp patch at the root supplies its attachment frame.
            for (auto offset : {glm::vec3(-0.01f, 0, -0.01f), glm::vec3(0, 0, 0.012f), glm::vec3(0.01f, 0, -0.01f)}) {
                JPH::Float3 pos;
                vec(guide.root + offset).StoreFloat3(&pos);
                settings.mScalpVertices.push_back(pos);
                JPH::HairSettings::SkinWeight weight{};
                weight.mJointIdx = 0;
                weight.mWeight = 1;
                settings.mScalpSkinWeights.push_back(weight);
            }
            settings.mScalpTriangles.emplace_back(3*i, 3*i+1, 3*i+2);
            for (unsigned k = 0; k < 4; ++k) {
                JPH::Float3 pos;
                vec(glm::mix(guide.root, guide.tip, k / 3.0f)).StoreFloat3(&pos);
                vertices.emplace_back(pos, k == 0 ? 0.0f : 1.0f);
            }
            strands.emplace_back(4*i, 4*i+4, 0);
        }
        settings.InitRenderAndSimulationStrands(vertices, strands);
        float distance = 0;
        settings.Init(distance);
        settings.InitCompute(&compute);
        hair = std::make_unique<JPH::Hair>(&settings, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::ObjectLayer{0});
        hair->Init(&compute);
        const auto identity = JPH::Mat44::sIdentity();
        hair->Update(settings.mMaxDeltaTime, identity, &identity, world.system, shaders, &compute, &queue);
        hair->OnTeleported();
    }
};

JoltCardHair::JoltCardHair(const std::array<HairGuide, 3>& guides) {
    ensure_registered();
    impl_ = std::make_unique<Impl>(guides);
}
JoltCardHair::~JoltCardHair() = default;

void JoltCardHair::reset() noexcept {
    impl_->first = true;
    impl_->accumulator = 0;
    impl_->offsets = {};
}

std::array<glm::vec3, 3> JoltCardHair::update(glm::vec3 head, glm::quat q, float seconds) {
    auto& s = *impl_;
    if (!finite(head) || !finite({q.x,q.y,q.z}) || !std::isfinite(q.w) || glm::dot(q,q) < 0.001f ||
        !std::isfinite(seconds) || seconds < 0) { reset(); return {}; }
    constexpr float step = 1.0f / 60;
    s.accumulator += seconds;
    if (s.first || seconds > 0.1f || glm::distance(head, s.previous_head) > 0.6f) {
        s.hair->OnTeleported();
        s.accumulator = step;
        s.first = false;
    }
    if (s.accumulator < step) return s.offsets;
    const unsigned ticks = std::min(4U, static_cast<unsigned>(std::min(s.accumulator, 0.1) / step));
    s.accumulator = std::fmod(s.accumulator, step);
    s.previous_head = head;
    q = glm::normalize(q);
    s.hair->SetPosition(vec(head));
    s.hair->SetRotation({q.x, q.y, q.z, q.w});
    const auto joint = s.hair->GetWorldTransform();
    s.hair->Update(ticks * step, joint.Inversed(), &joint, s.world.system, s.shaders, &s.compute, &s.queue);
    const auto* buffer = static_cast<const JPH::ComputeBufferCPU*>(s.hair->GetRenderPositionsCB());
    const auto* verts = static_cast<const JPH::Float3*>(buffer->GetData());
    for (unsigned i = 0; i < s.offsets.size(); ++i) {
        glm::vec3 delta = from(JPH::Vec3(verts[s.settings.mRenderStrands[i].mEndVtx - 1])) - s.guides[i].tip;
        const float length = glm::length(delta);
        s.offsets[i] = finite(delta) ? delta * (0.035f / std::max(0.035f, length)) : glm::vec3(0);
    }
    return s.offsets;
}
} // namespace nane

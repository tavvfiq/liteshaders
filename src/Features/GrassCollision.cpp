// Grass Collision: port of Bottled Shaders src/Features/GrassCollision.cpp + features/Grass Collision/Shaders (GPL-3.0).
// Grass bends away from actors walking through it and springs back.
//
// Per frame:
//   Main::Update (call site hooked, main thread)  QueueCollisions: up to 64 nearest loaded actors within 2048 units of
//                                                 the camera; each actor's Havok collision shapes become bounding
//                                                 spheres (camera-relative), up to 64 per actor, grouped in a 2D box.
//   first grass technique of the frame            Update: uploads them and runs GrassCollision/CollisionUpdateCS
//                                                 into a 512 x 512 camera-centred clipmap (4096 units, R32G32B32A32:
//                                                 lowest sphere height + its decaying trail, this and last frame).
//   every grass technique                         VS b5 = clipmap constants, VS t100 = clipmap (RunGrass.hlsl
//                                                 GRASS_COLLISION, both the engine and the Grass Optimizations
//                                                 instanced path; the latter only within its CollisionDistance).
// Deviation from Bottled: the update + binding hang on BSGrassShader::SetupTechnique (vtable 2) instead of
// SetupGeometry (6). Grass Optimizations owns SetupGeometry and skips the original for its buckets, so a second
// SetupGeometry wrapper would miss optimized passes depending on hook order; and binding per technique keeps VS b5
// ours even when the sky's sun/moon draw (SharedData::BindSunGlareVS) rebinds VS b5 in between.
// Not ported: TrackRagdolls / EnableBlur (Bottled settings that nothing reads), the profiler passes.
#include "D3D.h"
#include "Feature.h"
#include "Hook.h"
#include "PostProcess.h"
#include "ShaderCompiler.h"

#include <imgui.h>

namespace
{
	constexpr std::uint32_t kMaxBoundingBoxes = 64;
	constexpr std::uint32_t kMaxCollisionsPerBox = 64;
	constexpr std::uint32_t kMaxCollisions = kMaxBoundingBoxes * kMaxCollisionsPerBox;
	constexpr float         kMaxActorDistance = 2048.0f;
	constexpr float         kMinRadiusDistanceScale = 0.001f;  // skip shapes smaller than this fraction of their distance
	constexpr std::uint32_t kTextureSize = 512;                 // GrassCollision.hlsli TEXTURE_SIZE
	constexpr float         kWorldSize = 4096.0f;               // GrassCollision.hlsli WORLD_SIZE
	constexpr UINT          kCollisionSlot = 100;               // VS t100
	constexpr UINT          kPerFrameSlot = 5;                  // VS b5

	// ---- GPU layouts (CollisionUpdateCS.hlsl / GrassCollision.hlsli) ----
	struct alignas(16) BoundingBoxPacked
	{
		float         minExtent[2]{ FLT_MAX, FLT_MAX };
		float         maxExtent[2]{ -FLT_MAX, -FLT_MAX };
		std::uint32_t indexStart = 0, indexEnd = 0;
		float         pad0[2]{};
	};
	static_assert(sizeof(BoundingBoxPacked) == 32);

	struct alignas(16) PerFrame
	{
		float         posOffset[2];    // cell origin relative to the camera
		std::uint32_t arrayOrigin[2];  // clipmap wrap origin
		std::int32_t  validMargin[2];  // cells scrolled in since last frame (invalid history)
		float         timeDelta;
		std::uint32_t boundingBoxCount;
		float         cameraHeightDelta;
		float         pad0[3];
	};
	static_assert(sizeof(PerFrame) == 48);

	struct Sphere
	{
		float x, y, z, radius;
	};

	RE::NiPoint3 EyePosition() { return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().posAdjust.getEye(); }

	// Bottled Util::GetShapeBound / ExtractShapeBound: centre of mass + a radius from the shape's symmetric half extents
	bool ShapeBound(RE::bhkNiCollisionObject* a_object, RE::NiPoint3& a_centre, float& a_radius)
	{
		auto* body = a_object && a_object->body ? a_object->body->AsBhkRigidBody() : nullptr;
		auto* rigid = body ? skyrim_cast<RE::hkpRigidBody*>(body->referencedObject.get()) : nullptr;
		const auto* shape = rigid ? rigid->collidable.GetShape() : nullptr;
		if (!shape || shape->type == RE::hkpShapeType::kList)  // Bottled #1661 meant to skip list shapes (its cast tests the body)
			return false;
		RE::hkVector4 mass;
		body->GetCenterOfMassWorld(mass);
		float m[4];
		_mm_storeu_ps(m, mass.quad);
		const float scale = RE::bhkWorld::GetWorldScaleInverse();
		a_centre = RE::NiPoint3(m[0], m[1], m[2]) * scale;
		// (+dir) - (-dir), as Bottled after its "collision radius math" fix (44b34e08b); the sum gave wrong radii in game
		const auto half = [&](float x, float y, float z) {
			return 0.5f * (shape->GetMaximumProjection(RE::hkVector4{ x, y, z, 0.0f }) - shape->GetMaximumProjection(RE::hkVector4{ -x, -y, -z, 0.0f })) * scale;
		};
		const float hx = half(1, 0, 0), hy = half(0, 1, 0), hz = half(0, 0, 1);
		switch (shape->type) {
		case RE::hkpShapeType::kBox:
			a_radius = std::sqrt(hx * hx + hy * hy + hz * hz);
			break;
		case RE::hkpShapeType::kCylinder:
			a_radius = std::sqrt(std::max(hx, hy) * std::max(hx, hy) + hz * hz);
			break;
		default:  // capsule, sphere, convex, triangle, anything else
			a_radius = std::max({ hx, hy, hz });
			break;
		}
		return true;
	}

	ComPtr<ID3D11Buffer> MakeStructured(UINT a_stride, UINT a_count, ComPtr<ID3D11ShaderResourceView>& a_srv)
	{
		const D3D11_BUFFER_DESC desc{ a_stride * a_count, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
			D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, a_stride };
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = a_count;
		ComPtr<ID3D11Buffer> buffer;
		if (FAILED(D3D::device->CreateBuffer(&desc, nullptr, &buffer)) || FAILED(D3D::device->CreateShaderResourceView(buffer.Get(), &srv, &a_srv)))
			throw std::runtime_error("structured buffer creation failed");
		return buffer;
	}

	void Upload(ID3D11Buffer* a_buffer, const void* a_data, std::size_t a_bytes)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (a_bytes && SUCCEEDED(D3D::context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, a_data, a_bytes);
			D3D::context->Unmap(a_buffer, 0);
		}
	}
}

class GrassCollision final : public Feature
{
public:
	static GrassCollision& Self() { return Feature::Registrar<GrassCollision>::instance; }

	std::string_view Id() const override { return "GrassCollision"; }
	std::string_view DisplayName() const override { return "Grass Collision"; }

	void DrawSettings() override
	{
		ImGui::TextWrapped("Grass bends away from actors walking through it and springs back (Bottled Shaders port). "
						   "Needs Grass replacement; with Grass Optimizations only grass within its collision distance bends.");
		ImGui::Text("Status: %s | %u actors, %u shapes last frame", !hooksInstalled ? "hooks not installed" : (running ? "active" : "idle"), lastBoxes, lastShapes);
	}

	void ShaderDefines(std::vector<std::pair<std::string, std::string>>& a_out) const override { a_out.emplace_back("GRASS_COLLISION", ""); }

	// resolution-independent: created once with the device
	void SetupResources() override
	{
		perFrame.Create(D3D::device);
		const D3D11_TEXTURE2D_DESC desc{ kTextureSize, kTextureSize, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		if (!perFrame.Get() || FAILED(D3D::device->CreateTexture2D(&desc, nullptr, &texture)) ||
			FAILED(D3D::device->CreateShaderResourceView(texture.Get(), nullptr, &textureSrv)) ||
			FAILED(D3D::device->CreateUnorderedAccessView(texture.Get(), nullptr, &textureUav)))
			throw std::runtime_error("collision texture / constant buffer creation failed");
		boxes = MakeStructured(sizeof(BoundingBoxPacked), kMaxBoundingBoxes, boxesSrv);
		spheres = MakeStructured(sizeof(Sphere), kMaxCollisions, spheresSrv);
	}

	void FrameBoundary() override { updatedThisFrame = false; }

	void InstallHooks() override;

	// ---- main thread, Main::Update (Bottled QueueCollisions) ----
	void QueueCollisions()
	{
		queuedBoxes.clear();
		queuedSpheres.clear();
		if (!enabled || failed)
			return;
		const auto eye = EyePosition();
		struct Candidate
		{
			RE::ActorHandle handle;
			float           sqDistance;
		};
		std::vector<Candidate> candidates;
		const auto add = [&](RE::ActorHandle a_handle) {
			auto actor = a_handle.get();
			if (actor && actor->Is3DLoaded())
				if (const float d = eye.GetSquaredDistance(actor->GetPosition()); d <= kMaxActorDistance * kMaxActorDistance)
					candidates.push_back({ a_handle, d });
		};
		if (auto* lists = RE::ProcessLists::GetSingleton())
			for (auto& handle : lists->highActorHandles)
				add(handle);
		if (auto* player = RE::PlayerCharacter::GetSingleton())
			add(player->GetHandle());
		std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.sqDistance < b.sqDistance; });

		std::vector<Sphere> shapes;
		for (const auto& c : candidates) {
			auto actor = c.handle.get();
			auto* root = actor && actor->Is3DLoaded() ? actor->Get3D(false) : nullptr;
			if (!root)
				continue;
			const float distance = std::sqrt(c.sqDistance);
			shapes.clear();
			RE::BSVisit::TraverseScenegraphCollision(root, [&](RE::bhkNiCollisionObject* a_object) {
				RE::NiPoint3 centre;
				float        radius;
				if (ShapeBound(a_object, centre, radius) && radius >= distance * kMinRadiusDistanceScale) {
					centre -= eye;
					shapes.push_back({ centre.x, centre.y, centre.z, radius });
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			std::sort(shapes.begin(), shapes.end(), [](const Sphere& a, const Sphere& b) { return a.radius > b.radius; });

			BoundingBoxPacked box;
			box.indexStart = box.indexEnd = static_cast<std::uint32_t>(queuedSpheres.size());
			for (const auto& s : shapes) {
				queuedSpheres.push_back(s);
				box.minExtent[0] = std::min(box.minExtent[0], s.x - s.radius);
				box.minExtent[1] = std::min(box.minExtent[1], s.y - s.radius);
				box.maxExtent[0] = std::max(box.maxExtent[0], s.x + s.radius);
				box.maxExtent[1] = std::max(box.maxExtent[1], s.y + s.radius);
				if (++box.indexEnd - box.indexStart == kMaxCollisionsPerBox)
					break;
			}
			if (box.indexStart != box.indexEnd) {
				queuedBoxes.push_back(box);
				if (queuedBoxes.size() == kMaxBoundingBoxes)
					break;
			}
		}
	}

	// ---- render thread, every grass technique (Bottled Update, once per frame, + per-technique binding) ----
	void BeforeGrassTechnique()
	{
		running = enabled && !failed && textureSrv;
		if (!running)
			return;
		if (!updatedThisFrame) {
			updatedThisFrame = true;
			try {
				UpdateTexture();
			} catch (const std::exception& e) {
				running = false;
				Fail(e.what());
				return;
			}
		}
		ID3D11Buffer* cb = perFrame.Get();
		ID3D11ShaderResourceView* srv = textureSrv.Get();
		D3D::context->VSSetConstantBuffers(kPerFrameSlot, 1, &cb);
		D3D::context->VSSetShaderResources(kCollisionSlot, 1, &srv);
	}

	bool hooksInstalled = false;

private:
	void UpdateTexture()
	{
		if (ShaderCompiler::Generation() != compiledGeneration) {
			compiledGeneration = ShaderCompiler::Generation();
			updateCS.Reset();
			const auto path = std::filesystem::path("Data") / "Shaders" / "GrassCollision" / "CollisionUpdateCS.hlsl";
			if (auto code = ShaderCompiler::Compile({ path, "main", "cs_5_0", {} }))
				D3D::device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &updateCS);
		}
		if (!updateCS)
			throw std::runtime_error("GrassCollision/CollisionUpdateCS.hlsl failed to compile (see log)");

		// clipmap scroll: cells of kWorldSize / kTextureSize units, centred on the camera
		const auto eye = EyePosition();
		const float cellSize = kWorldSize / kTextureSize;
		const float cellX = std::round(eye.x / cellSize), cellY = std::round(eye.y / cellSize);
		if (!historyValid) {
			prevCell[0] = cellX, prevCell[1] = cellY, prevEyeZ = eye.z;
			historyValid = true;
		}
		PerFrame data{};
		data.posOffset[0] = cellX * cellSize - eye.x;
		data.posOffset[1] = cellY * cellSize - eye.y;
		// unsigned wrap as in Bottled ((int - uint) % uint); 2^32 is a multiple of 512, so this is the positive modulo
		data.arrayOrigin[0] = (static_cast<std::uint32_t>(static_cast<std::int32_t>(cellX)) - kTextureSize / 2) % kTextureSize;
		data.arrayOrigin[1] = (static_cast<std::uint32_t>(static_cast<std::int32_t>(cellY)) - kTextureSize / 2) % kTextureSize;
		data.validMargin[0] = static_cast<std::int32_t>(prevCell[0] - cellX);
		data.validMargin[1] = static_cast<std::int32_t>(prevCell[1] - cellY);
		auto* ui = RE::UI::GetSingleton();
		data.timeDelta = ui && ui->GameIsPaused() ? 0.0f : RE::GetSecondsSinceLastFrame();
		data.cameraHeightDelta = prevEyeZ - eye.z;
		data.boundingBoxCount = static_cast<std::uint32_t>(std::min<std::size_t>(queuedBoxes.size(), kMaxBoundingBoxes));
		prevCell[0] = cellX, prevCell[1] = cellY, prevEyeZ = eye.z;

		Upload(spheres.Get(), queuedSpheres.data(), std::min<std::size_t>(queuedSpheres.size(), kMaxCollisions) * sizeof(Sphere));
		Upload(boxes.Get(), queuedBoxes.data(), data.boundingBoxCount * sizeof(BoundingBoxPacked));
		lastBoxes = data.boundingBoxCount;
		lastShapes = static_cast<std::uint32_t>(queuedSpheres.size());
		queuedBoxes.clear();
		queuedSpheres.clear();
		perFrame.Update(D3D::context, data);

		auto* c = D3D::context;
		ID3D11Buffer* cb = perFrame.Get();
		ID3D11ShaderResourceView* srvs[] = { boxesSrv.Get(), spheresSrv.Get() };
		ID3D11UnorderedAccessView* uav = textureUav.Get();
		// t100 may still be bound to the VS from the last grass technique: a UAV write would null it anyway
		ID3D11ShaderResourceView* nullSrv = nullptr;
		c->VSSetShaderResources(kCollisionSlot, 1, &nullSrv);
		c->CSSetConstantBuffers(0, 1, &cb);
		c->CSSetShaderResources(0, 2, srvs);
		c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		c->CSSetShader(updateCS.Get(), nullptr, 0);
		c->Dispatch(kTextureSize / 8, kTextureSize / 8, 1);

		ID3D11Buffer*              nullCb = nullptr;
		ID3D11ShaderResourceView*  nullSrvs[2]{};
		ID3D11UnorderedAccessView* nullUav = nullptr;
		c->CSSetShader(nullptr, nullptr, 0);
		c->CSSetConstantBuffers(0, 1, &nullCb);
		c->CSSetShaderResources(0, 2, nullSrvs);
		c->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}

	PostProcess::ConstantBuffer<PerFrame> perFrame;
	ComPtr<ID3D11Texture2D>               texture;
	ComPtr<ID3D11ShaderResourceView>      textureSrv, boxesSrv, spheresSrv;
	ComPtr<ID3D11UnorderedAccessView>     textureUav;
	ComPtr<ID3D11Buffer>                  boxes, spheres;
	ComPtr<ID3D11ComputeShader>           updateCS;
	std::uint32_t                         compiledGeneration = ~0u;
	std::vector<BoundingBoxPacked>        queuedBoxes;
	std::vector<Sphere>                   queuedSpheres;
	float                                 prevCell[2]{}, prevEyeZ = 0.0f;
	bool                                  historyValid = false;
	bool                                  updatedThisFrame = false;
	bool                                  running = false;
	std::uint32_t                         lastBoxes = 0, lastShapes = 0;
};

namespace
{
	struct MainUpdate_QueueCollisions
	{
		static void thunk()
		{
			func();
			GrassCollision::Self().QueueCollisions();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShader_SetupTechnique
	{
		static bool thunk(RE::BSShader* a_this, std::uint32_t a_technique)
		{
			const bool result = func(a_this, a_technique);
			GrassCollision::Self().BeforeGrassTechnique();
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

// Sites: Bottled GrassCollision::Hooks::Install (Main::Update call 35565/36564 + SE 0x748 / AE 0xC26 / AE 1.7.99+ 0xC38);
// SetupTechnique instead of Bottled's SetupGeometry (see the file header).
void GrassCollision::InstallHooks()
{
	const std::uintptr_t queueSite = REL::RelocationID(35565, 36564).address() + hook::Select<std::uintptr_t>(0x748, 0xC26, 0xC38);
	if (!hook::CallSite<MainUpdate_QueueCollisions>("GrassCollision Main::Update", queueSite))
		throw std::runtime_error("the Grass Collision Main::Update call site is not the expected call (see log)");
	REL::Relocation<std::uintptr_t> grassVtbl{ RE::VTABLE_BSGrassShader[0] };
	BSGrassShader_SetupTechnique::func = grassVtbl.write_vfunc(0x2, BSGrassShader_SetupTechnique::thunk);
	hooksInstalled = true;
	logger::info("[{}] hooks installed: Main::Update call site, BSGrassShader::SetupTechnique", Id());
}

static Feature::Registrar<GrassCollision> reg;

#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/CharacterInteraction.h"
#include "Engine/Engine.h"
#include "Engine/Resource/MaterialBuilder.h"

#include <fstream>
#include <thread>

#include <spdlog/spdlog.h>

#include "Application.h"
#include "Utility/Utility.h"

#include <scene.h>
#include <Importer.hpp>
#include <postprocess.h>
#include <cereal/archives/xml.hpp>

using namespace physx;

// Longest single frame update() will simulate, in seconds. Anything beyond this
// is dropped rather than stepped -- physics falls behind wall clock, which is
// always preferable to a step large enough to tunnel actors out of the world.
static const float PHYSX_MAX_ELAPSED_SECONDS = 1.0f / 15.0f;

namespace
{
	// Rejects any shape carrying a bit in 'exclude'. See the header for why an
	// include mask cannot do this job.
	//
	// eBLOCK for everything else, NOT eTOUCH: these are blocking single-hit
	// queries and eTOUCH would have the buffer discard the hit for want of a
	// touch array.
	struct ExcludeGroupFilter : public PxQueryFilterCallback
	{
		PxU32 exclude = 0;

		PxQueryHitType::Enum preFilter(const PxFilterData& /*queryData*/, const PxShape* shape,
		                               const PxRigidActor* /*actor*/, PxHitFlags& /*flags*/) override
		{
			if (shape && (shape->getQueryFilterData().word0 & exclude))
				return PxQueryHitType::eNONE;

			return PxQueryHitType::eBLOCK;
		}

		PxQueryHitType::Enum postFilter(const PxFilterData& /*queryData*/,
		                                const PxQueryHit& /*hit*/) override
		{
			return PxQueryHitType::eBLOCK;
		}
	};
}

PhysicsManager* PhysicsManager::s_Instance = nullptr;

PhysicsManager::PhysicsManager() :
    m_substepCount(1),
    m_sceneDesc(nullptr),
    m_foundation(nullptr),
    m_physics(nullptr),
    m_dispatcher(nullptr),
    m_cuda(nullptr),
    m_scene(nullptr),
    m_cctManager(nullptr),
    m_cooking(nullptr),
    m_material(nullptr),
    m_pvd(nullptr),
    m_transport(nullptr),
    m_gravity(PxVec3(PHYSX_DEFAULT_GRAVITY))
{
    if (s_Instance)
    {
        Utility::Error("Pointer to class \'PhysicsManager\' is invalid");
    }
    s_Instance = this;

    try
    {
        std::ifstream ifs_physics("config/physics.xml");
        cereal::XMLInputArchive physics_config(ifs_physics);

        physics_config(m_configuration);
    }
    catch (cereal::Exception& ex)
    {
        spdlog::get("core")->warn("Failed to load physics configuration: {}, default values used", ex.what());

        m_configuration = PhysicsConfiguration();

        std::ofstream ofs_physics("config/physics.xml");
        cereal::XMLOutputArchive physics_config(ofs_physics);

        physics_config(m_configuration);
    }

    m_scale.length = PHYSX_DEFAULT_SCALE;
    m_scale.speed  = PHYSX_DEFAULT_SPEED;
	
    m_foundation = PxCreateFoundation(PX_PHYSICS_VERSION, m_allocator, m_errorCallback);
    if (!m_foundation)
    {
        Utility::Error("PhysX::PxCreateFoundation Failed");
    }

#ifdef ENABLE_DEBUG
    bool recordMemoryAllocations = true;
#else
    bool recordMemoryAllocations = false;
#endif

	m_pvd = PxCreatePvd(*m_foundation);
	m_transport = PxDefaultPvdSocketTransportCreate("127.0.0.1", 5425, 10);
	auto pvd_connect = m_pvd->connect(*m_transport, PxPvdInstrumentationFlag::eALL);

    m_physics = PxCreatePhysics(PX_PHYSICS_VERSION, *m_foundation, m_scale, /*recordMemoryAllocations*/false, m_pvd);
    if (!m_physics)
    {
        Utility::Error("PhysX::PxCreatePhysics failed!");
    }

	// Joints (ConstraintManager) live in PhysXExtensions, whose documented
	// contract is this call before first use. It also registers the joints
	// with PVD, without which they never appear there.
	if (m_physics && !PxInitExtensions(*m_physics, m_pvd))
	{
		spdlog::error("PhysX::PxInitExtensions failed — constraints may misbehave");
	}

	PxCookingParams cookingParams(m_scale);
	// IMPORTANT: GPU cooking disabled - causes crashes in nvgpucomp32.dll with convex meshes
	cookingParams.buildGPUData = false;  // Was: m_configuration.gpu
	
	// Enable mesh welding to fix stacked TrenchBroom box issues
	cookingParams.meshWeldTolerance = 0.01f;  // Merge vertices within 0.01 units
	cookingParams.meshPreprocessParams = PxMeshPreprocessingFlag::eWELD_VERTICES;
	
    m_cooking = PxCreateCooking(PX_PHYSICS_VERSION, *m_foundation, cookingParams);
    if (!m_cooking)
    {
        Utility::Error("PhysX::PxCreateCooking failed!");
    }

    int nthreads = m_configuration.threads;
    if (static_cast<unsigned int>(nthreads) > std::thread::hardware_concurrency()) { nthreads = std::thread::hardware_concurrency(); }
#ifdef PHYSX_LIMIT_MAX_THREADS
    if (static_cast<unsigned int>(nthreads) > PHYSX_MAX_THREADS) { nthreads = PHYSX_MAX_THREADS; }
#endif
    if (nthreads < 0) { nthreads = 0; }

	static bool using_gpu = false;
	// DISABLED: CUDA context manager creation causes nvgpucomp32.dll crashes with convex meshes
	// Even creating the context manager loads GPU libs, so we skip it entirely
	/*
	if (m_configuration.gpu)
	{
		PxCudaContextManagerDesc cudaContextManagerDesc;
		cudaContextManagerDesc.interopMode = PxCudaInteropMode::NO_INTEROP;
		
		m_cuda = PxCreateCudaContextManager(*m_foundation, cudaContextManagerDesc, PxGetProfilerCallback());

		if (m_cuda)
		{
			if (!m_cuda->contextIsValid())
			{
				m_cuda->release();
				m_cuda = nullptr;

				m_configuration.gpu = false;
				using_gpu = false;

				spdlog::error("PxCudaContext is invalid, PhysX GPU acceleration is not supported on this system");
			}
			else
			{
				using_gpu = true;
				spdlog::info("PxCudaContext created successfully, using GPU acceleration");
			}
		}
	}
	*/
	spdlog::info("PhysicsManager: GPU acceleration disabled (prevents convex mesh crashes)");
	//		}
	//	}
	//	else
	//	{
	//		spdlog::error("Failed to initialize PxCudaContextManager, PhysX GPU acceleration is not supported on this system");

	//		m_configuration.gpu = false;
	//		using_gpu = false;
	//	}
	//}

	m_dispatcher = PxDefaultCpuDispatcherCreate(nthreads);
	if (!m_dispatcher) { Utility::Error("PhysX::CreateCpuDispatcher failed! Attempted to allocate " + std::to_string(nthreads) + " threads"); }

	spdlog::info(std::string("PhysX Version {0}.{1}.{2} utilizing {3} CPU threads") + std::string(using_gpu ? " with GPU Acceleration" : " "), 
		PX_PHYSICS_VERSION_MAJOR, PX_PHYSICS_VERSION_MINOR, PX_PHYSICS_VERSION_BUGFIX, nthreads);

	if (m_cuda)
	{
		spdlog::info("CUDA Driver Version {0} on device {1}", m_cuda->getDriverVersion(), m_cuda->getDeviceName());
	}

	if (!pvd_connect)
	{
		spdlog::warn("PhysX - Failed to connect to PVD at 127.0.0.1:5425");
	}
	else
	{
		spdlog::debug("PhysX - Connected to PVD at 127.0.0.1:5425");
	}

    m_material = m_physics->createMaterial(PHYSX_DEFAULT_MATERIAL);
}
PhysicsManager::~PhysicsManager()
{
    destroyScene();

	//m_cuda->release();

	// Release order matters: every module created from the foundation must be
	// released BEFORE the foundation itself, or PxFoundation::release() reports
	// "pending module references" (error code 8). Cooking is a separate module
	// (PxCreateCooking) and was previously leaked, which triggered that error.
	if (m_cooking)    { m_cooking->release();    m_cooking    = nullptr; }
	if (m_dispatcher) { m_dispatcher->release(); m_dispatcher = nullptr; }

	// Extensions hold a foundation reference too; close them before physics.
	if (m_physics) { PxCloseExtensions(); }

	// Releasing physics also releases everything it created (materials, meshes,
	// shapes, etc.), so m_material must not be released separately.
	if (m_physics)    { m_physics->release();    m_physics    = nullptr; }

	// PVD must be released after physics but before the foundation/transport.
	if (m_pvd)        { m_pvd->release();        m_pvd        = nullptr; }
	if (m_transport)  { m_transport->release();  m_transport  = nullptr; }
	if (m_foundation) { m_foundation->release(); m_foundation = nullptr; }

    s_Instance = nullptr;
}

void PhysicsManager::update(irr::f32 dt)
{
    if (!m_scene) { return; }

    // dt arrives in MILLISECONDS -- Engine::run() passes fixedDeltaMs. simulate()
    // takes SECONDS. Feeding it dt directly would advance ~16 seconds per tick.
    float elapsed = dt / 1000.0f;

    if (elapsed <= 0.0f) { return; }

    // Engine::run() already clamps its frame time and calls this from a fixed
    // timestep loop, so elapsed is 1/60 in practice. Clamp anyway: this is the
    // only thing standing between a stalled caller and one enormous step that
    // would fling every actor through the level.
    if (elapsed > PHYSX_MAX_ELAPSED_SECONDS) { elapsed = PHYSX_MAX_ELAPSED_SECONDS; }

    // Substeps DIVIDE the timestep -- they do not each advance a full one. The
    // previous version called simulate(1/60) m_substepCount times per 1/60s
    // tick, which advanced physics at m_substepCount x real time rather than
    // refining the solve. See PHYSX_DEFAULT_GRAVITY for the tuning that had been
    // built on top of that.
    const PxReal step = elapsed / static_cast<PxReal>(m_substepCount);

    for (auto i = 0U; i < m_substepCount; i++) 
    {
        m_scene->simulate(step);
        m_scene->fetchResults(true);
    }
}

void PhysicsManager::createScene()
{
    if (!m_scene) 
    {
        if (!m_sceneDesc)
        {
            m_sceneDesc = new PxSceneDesc(m_physics->getTolerancesScale());

            m_sceneDesc->gravity = m_gravity;
            m_sceneDesc->cpuDispatcher = m_dispatcher;
            // Same collisions as PxDefaultSimulationFilterShader, plus contact
            // reports for bodies tagged IMPACT_REPORT. See ImpactEvents.h.
            m_sceneDesc->filterShader = ImpactEvents::filterShader;
            m_sceneDesc->simulationEventCallback = ImpactEvents::callback();

			if (m_configuration.gpu)
			{
				// DISABLED: GPU dynamics cause crashes with convex meshes (nvgpucomp32.dll)
				// m_sceneDesc->cudaContextManager = m_cuda;
				// m_sceneDesc->flags |= PxSceneFlag::eENABLE_GPU_DYNAMICS;
				// m_sceneDesc->broadPhaseType = PxBroadPhaseType::eGPU;
				
				spdlog::warn("PhysicsManager: GPU acceleration disabled (incompatible with convex meshes)");
			
				m_sceneDesc->gpuMaxNumPartitions = 8;
			}
        }

        m_scene = m_physics->createScene(*m_sceneDesc);

#if defined(_DEBUG)
        // Stream richer data to the PhysX Visual Debugger. Only useful in Debug:
        // Release links the release PhysX libs (PX_SUPPORT_PVD == 0), where
        // getScenePvdClient() returns null and this whole block is a no-op.
        if (PxPvdSceneClient* pvdClient = m_scene->getScenePvdClient())
        {
            pvdClient->setScenePvdFlag(PxPvdSceneFlag::eTRANSMIT_CONSTRAINTS, true);
            pvdClient->setScenePvdFlag(PxPvdSceneFlag::eTRANSMIT_CONTACTS, true);
            pvdClient->setScenePvdFlag(PxPvdSceneFlag::eTRANSMIT_SCENEQUERIES, true);
        }
#endif
    }
    if (!m_cctManager)
    {
       m_cctManager = PxCreateControllerManager(*m_scene);
    }
}
void PhysicsManager::destroyScene()
{
    if (m_cctManager) 
    {
        if (m_cctManager->getNbControllers() > 0) 
        {
            m_cctManager->purgeControllers();
        }
    }

    if (m_cctManager) 
    {
        m_cctManager->release();
        m_cctManager = nullptr;
    }

    // Pending impacts hold values only, but they describe this scene. The
    // surface tables describe its meshes, which go with it.
    ImpactEvents::clear();

    // Entries name actors of the scene being torn down, and resolvePassable
    // reads their bounds.
    CharacterInteraction::clearPassable();
    ImpactEvents::forgetTriangleSurfaces();

    if (m_scene) 
    {
        m_scene->release();
        m_scene = nullptr;
    }

    if (m_sceneDesc)
    {
        delete m_sceneDesc;
        m_sceneDesc = nullptr;
    }
}

//void PhysicsManager::cookTriangleMeshFromFile(std::string file, PxRigidDynamic*& actor, PxVec3 pos, PxQuat rot, PxVec3 scale)
//{
//	Assimp::Importer importer;
//	auto scene = const_cast<aiScene*>(importer.ReadFile(file, aiProcess_Triangulate | aiProcess_JoinIdenticalVertices | aiProcess_MakeLeftHanded | aiProcess_FlipWindingOrder));
//
//	if (!scene || scene->mFlags == AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode) {
//		spdlog::error("PhysicsManager::cookTriangleMeshFromFile() - Failed to import physics mesh error: {0}", std::string(importer.GetErrorString()));
//		return;
//	}
//
//	std::vector<aiMesh*> meshes;
//	for (auto i = 0U; i < scene->mRootNode->mNumMeshes; i++) {
//		meshes.push_back(scene->mMeshes[scene->mRootNode->mMeshes[i]]);
//	}
//
//	for (aiMesh* m : meshes) {
//		std::vector<PxVec3> vertices;
//		std::vector<PxU32> indices;
//
//		for (auto i = 0U; i < m->mNumVertices; i++) {
//			PxVec3 v;
//
//			v.x = m->mVertices[i].x;
//			v.y = m->mVertices[i].y;
//			v.z = m->mVertices[i].z;
//
//			vertices.push_back(v);
//		}
//
//		for (auto i = 0U; i < m->mNumFaces; i++) {
//			aiFace face = m->mFaces[i];
//			for (auto j = 0U; j < face.mNumIndices; j++) {
//				indices.push_back(face.mIndices[j]);
//			}
//		}
//
//		this->cookTriangleMesh(actor, vertices.size(), indices.size(), &vertices[0], &indices[0], pos, rot, scale);
//
//		vertices.clear();
//		indices.clear();
//	}
//
//	importer.FreeScene();
//}
//
//void PhysicsManager::cookTriangleMesh(PxRigidDynamic*& actor, PxU32 vertexCount, PxU32 indexCount, void* vertices, void* indices, PxVec3 pos, PxQuat rot, PxVec3 scale)
//{
//    PxTriangleMeshDesc desc;
//
//    desc.points.count = vertexCount;
//    desc.points.stride = sizeof(PxVec3);
//    desc.points.data = vertices;
//    
//    desc.triangles.count = indexCount / 3;
//    desc.triangles.stride = 3 * sizeof(PxU32);
//    desc.triangles.data = indices;
//
//	PxDefaultMemoryOutputStream writeBuffer;
//	bool status = m_cooking->cookTriangleMesh(desc, writeBuffer);
//	if (!status)
//	{
//		return;
//	}
//
//	PxDefaultMemoryInputData readBuffer(writeBuffer.getData(), writeBuffer.getSize());
//
//	PxTriangleMesh* triMesh = m_physics->createTriangleMesh(readBuffer);
//	actor = m_physics->createRigidDynamic(PxTransform(pos, rot));
//
//	actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);
//
//	PxTriangleMeshGeometry triGeom;
//	triGeom.triangleMesh = triMesh;
//
//	// DEBUG: Not sure if the right way to do this in PhysX 4.4
//	PxShape* TriMeshShape = m_physics->createShape(triGeom, *m_material);
//
//	PxFilterData filterData;
//	filterData.word0 = RHG_STATIC;
//	TriMeshShape->setQueryFilterData(filterData);
//
//	// DEBUG: Not sure if the right way to do this in PhysX 4.4
//	actor->attachShape(*TriMeshShape);
//
//	m_scene->addActor(*actor);
//}

static irr::core::vector3df getVertexPos(void* verts, irr::video::E_VERTEX_TYPE type, irr::u32 i)
{
    switch (type)
    {
    case irr::video::EVT_2TCOORDS:  return static_cast<irr::video::S3DVertex2TCoords*>(verts)[i].Pos;
    case irr::video::EVT_TANGENTS:  return static_cast<irr::video::S3DVertexTangents*>(verts)[i].Pos;
    default:                        return static_cast<irr::video::S3DVertex*>(verts)[i].Pos;
    }
}

// Where a mesh buffer sits relative to its mesh. The parts of an animated glTF
// (and any buffer bound 1:1 to a joint) keep their node transform, scale
// included, on SSkinMeshBuffer::Transformation and only the renderer applies it.
// Cooking the raw vertices gave a steam engine with a 0.01 node scale a collider
// 100 times its size: invisible walls across the whole map. Identity otherwise.
static irr::core::matrix4 bufferTransform(irr::scene::IMesh* mesh, irr::u32 bufferIndex)
{
	auto* animated = dynamic_cast<irr::scene::IAnimatedMesh*>(mesh);
	if (!animated || animated->getMeshType() != irr::scene::EAMT_SKINNED)
		return irr::core::matrix4();
	return static_cast<irr::scene::SSkinMeshBuffer*>(mesh->getMeshBuffer(bufferIndex))->Transformation;
}

// A mirrored transform turns triangles inside out; PhysX is one-sided, so swap
// the winding back for the triangles from firstIndex on.
static void fixMirroredWinding(const irr::core::matrix4& m, std::vector<PxU32>& indices, size_t firstIndex)
{
	const irr::core::vector3df x(m[0], m[1], m[2]), y(m[4], m[5], m[6]), z(m[8], m[9], m[10]);
	if (x.crossProduct(y).dotProduct(z) >= 0.0f)
		return;
	for (size_t t = firstIndex; t + 2 < indices.size(); t += 3)
		std::swap(indices[t + 1], indices[t + 2]);
}

// Impact surface of one mesh buffer: its first texture through MaterialBuilder
// (the footstep classifier), as an E_MANAGED_MATERIAL value. 0 = default.
static uint16_t bufferSurface(irr::scene::IMeshBuffer* buffer)
{
	if (!buffer || !Engine::Get())
		return 0;
	irr::video::ITexture* tex = buffer->getMaterial().getTexture(0);
	if (!tex)
		return 0;
	return static_cast<uint16_t>(Engine::Get()->getMaterialBuilder().getMaterialFromTexture(
		Utility::FilenameFromPath(std::string(tex->getName().getPath().c_str()))));
}

void PhysicsManager::cookTriangleMeshFromMemory(irr::scene::IMesh* trimesh, PxRigidDynamic*& actor, PxVec3 pos, PxQuat rot, PxVec3 scale)
{
	// Collect ALL vertices and indices from ALL mesh buffers into single arrays
	// This merges fragmented geometry (e.g., TrenchBroom brushes) into one continuous mesh
	std::vector<PxVec3> allVertices;
	std::vector<PxU32> allIndices;
	std::vector<ImpactEvents::SurfaceRun> surfaceRuns; // which triangles came from which texture

	spdlog::debug("PhysicsManager: Merging {} mesh buffers into single collision mesh", trimesh->getMeshBufferCount());

	for (auto bufferIdx = 0U; bufferIdx < trimesh->getMeshBufferCount(); bufferIdx++)
	{
		auto* mesh = trimesh->getMeshBuffer(bufferIdx);
		const irr::core::matrix4 partTransform = bufferTransform(trimesh, bufferIdx);

		irr::u16* ilist = mesh->getIndices();
		void* verts = mesh->getVertices();
		irr::video::E_VERTEX_TYPE vtype = mesh->getVertexType();

		// Track the vertex offset for this buffer (for index adjustment)
		PxU32 vertexOffset = static_cast<PxU32>(allVertices.size());

		surfaceRuns.push_back({ static_cast<PxU32>(allIndices.size() / 3), bufferSurface(mesh) });
		const size_t firstIndex = allIndices.size();

		for (auto i = 0U; i < mesh->getVertexCount(); i++)
		{
			irr::core::vector3df p = getVertexPos(verts, vtype, i);
			partTransform.transformVect(p);
			allVertices.push_back(PxVec3(p.X * scale.x, p.Y * scale.y, p.Z * scale.z));
		}

		// Detect quads vs triangles based on index count
		irr::u32 indexCount = mesh->getIndexCount();
		bool isQuadMesh = false;

		// Conservative heuristic: Only treat as quads if there's strong evidence
		// - Divisible by 4 (could be quads)
		// - NOT divisible by 3 (can't be triangles)
		// Examples: 8, 16, 20, 28, 32, 40, 44... are quads
		// Examples: 12, 24, 36, 48... are triangles (divisible by both, assume triangles)
		if (indexCount % 4 == 0 && indexCount % 3 != 0)
		{
			isQuadMesh = true;
			spdlog::debug("PhysicsManager: Buffer {} - Detected QUAD mesh ({} indices)", bufferIdx, indexCount);
		}
		else if (indexCount % 3 == 0)
		{
			spdlog::debug("PhysicsManager: Buffer {} - Detected TRIANGLE mesh ({} indices)", bufferIdx, indexCount);
		}
		else
		{
			spdlog::warn("PhysicsManager: Buffer {} - Unusual index count {} (not cleanly divisible by 3 or 4)", 
				bufferIdx, indexCount);
		}

		if (isQuadMesh)
		{
			// Convert quads to triangles (split each quad into 2 triangles)
			spdlog::debug("PhysicsManager: Buffer {} - Triangulating {} quads -> {} triangles", 
				bufferIdx, indexCount / 4, (indexCount / 4) * 2);

			for (auto i = 0U; i < indexCount; i += 4)
			{
				// First triangle: 0, 1, 2 (adjusted by vertex offset)
				allIndices.push_back(vertexOffset + ilist[i + 0]);
				allIndices.push_back(vertexOffset + ilist[i + 1]);
				allIndices.push_back(vertexOffset + ilist[i + 2]);

				// Second triangle: 0, 2, 3 (adjusted by vertex offset)
				allIndices.push_back(vertexOffset + ilist[i + 0]);
				allIndices.push_back(vertexOffset + ilist[i + 2]);
				allIndices.push_back(vertexOffset + ilist[i + 3]);
			}
		}
		else
		{
			// Assume triangles, copy indices with vertex offset adjustment
			for (auto i = 0U; i < indexCount; i++)
			{
				allIndices.push_back(vertexOffset + ilist[i]);
			}
		}

		fixMirroredWinding(partTransform, allIndices, firstIndex);
	}

	spdlog::debug("PhysicsManager: Created merged mesh with {} vertices, {} triangles", 
		allVertices.size(), allIndices.size() / 3);

	// Now cook the SINGLE merged mesh
	PxTriangleMeshDesc desc;

	desc.points.count = static_cast<PxU32>(allVertices.size());
	desc.points.stride = sizeof(PxVec3);
	desc.points.data = allVertices.data();

	desc.triangles.count = static_cast<PxU32>(allIndices.size() / 3);
	desc.triangles.stride = 3 * sizeof(PxU32);
	desc.triangles.data = allIndices.data();

	PxDefaultMemoryOutputStream writeBuffer;
	bool status = m_cooking->cookTriangleMesh(desc, writeBuffer);
	if (!status)
	{
		spdlog::error("PhysicsManager: Failed to cook triangle mesh");
		return;
	}

	PxDefaultMemoryInputData readBuffer(writeBuffer.getData(), writeBuffer.getSize());

	PxTriangleMesh* triMesh = m_physics->createTriangleMesh(readBuffer);
	ImpactEvents::setTriangleSurfaces(triMesh, std::move(surfaceRuns));
	
	// Log triangle count after cooking (will be less if duplicates were removed)
	spdlog::debug("PhysicsManager: Cooked mesh has {} triangles (removed {} duplicates)", 
		triMesh->getNbTriangles(), 
		(allIndices.size() / 3) - triMesh->getNbTriangles());
	
	actor = m_physics->createRigidDynamic(PxTransform(pos, rot));

	actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);

	PxTriangleMeshGeometry triGeom;
	triGeom.triangleMesh = triMesh;

	PxShape* TriMeshShape = m_physics->createShape(triGeom, *m_material);

	PxFilterData filterData;
	filterData.word0 = RHG_STATIC;
	TriMeshShape->setQueryFilterData(filterData);

	actor->attachShape(*TriMeshShape);

	m_scene->addActor(*actor);
}

void PhysicsManager::cookStaticTriangleMeshFromMemory(irr::scene::IMesh* trimesh, PxRigidStatic*& actor, PxVec3 pos, PxQuat rot, PxVec3 scale, PxU32 queryFilterWord0)
{
	std::vector<PxVec3> allVertices;
	std::vector<PxU32> allIndices;
	std::vector<ImpactEvents::SurfaceRun> surfaceRuns; // which triangles came from which texture

	for (auto bufferIdx = 0U; bufferIdx < trimesh->getMeshBufferCount(); bufferIdx++)
	{
		auto* mesh = trimesh->getMeshBuffer(bufferIdx);
		const irr::core::matrix4 partTransform = bufferTransform(trimesh, bufferIdx);

		irr::u16* ilist = mesh->getIndices();
		void* verts = mesh->getVertices();
		irr::video::E_VERTEX_TYPE vtype = mesh->getVertexType();

		PxU32 vertexOffset = static_cast<PxU32>(allVertices.size());

		surfaceRuns.push_back({ static_cast<PxU32>(allIndices.size() / 3), bufferSurface(mesh) });
		const size_t firstIndex = allIndices.size();

		for (auto i = 0U; i < mesh->getVertexCount(); i++)
		{
			irr::core::vector3df p = getVertexPos(verts, vtype, i);
			partTransform.transformVect(p);
			allVertices.push_back(PxVec3(p.X * scale.x, p.Y * scale.y, p.Z * scale.z));
		}

		irr::u32 indexCount = mesh->getIndexCount();
		bool isQuadMesh = (indexCount % 4 == 0 && indexCount % 3 != 0);

		if (isQuadMesh)
		{
			for (auto i = 0U; i < indexCount; i += 4)
			{
				allIndices.push_back(vertexOffset + ilist[i + 0]);
				allIndices.push_back(vertexOffset + ilist[i + 1]);
				allIndices.push_back(vertexOffset + ilist[i + 2]);
				allIndices.push_back(vertexOffset + ilist[i + 0]);
				allIndices.push_back(vertexOffset + ilist[i + 2]);
				allIndices.push_back(vertexOffset + ilist[i + 3]);
			}
		}
		else
		{
			for (auto i = 0U; i < indexCount; i++)
				allIndices.push_back(vertexOffset + ilist[i]);
		}

		fixMirroredWinding(partTransform, allIndices, firstIndex);
	}

	PxTriangleMeshDesc desc;
	desc.points.count    = static_cast<PxU32>(allVertices.size());
	desc.points.stride   = sizeof(PxVec3);
	desc.points.data     = allVertices.data();
	desc.triangles.count = static_cast<PxU32>(allIndices.size() / 3);
	desc.triangles.stride = 3 * sizeof(PxU32);
	desc.triangles.data  = allIndices.data();

	PxDefaultMemoryOutputStream writeBuffer;
	if (!m_cooking->cookTriangleMesh(desc, writeBuffer))
	{
		spdlog::error("PhysicsManager::cookStaticTriangleMeshFromMemory: failed to cook mesh");
		return;
	}

	PxDefaultMemoryInputData readBuffer(writeBuffer.getData(), writeBuffer.getSize());
	PxTriangleMesh* triMesh = m_physics->createTriangleMesh(readBuffer);
	ImpactEvents::setTriangleSurfaces(triMesh, std::move(surfaceRuns));

	actor = m_physics->createRigidStatic(PxTransform(pos, rot));

	PxTriangleMeshGeometry triGeom;
	triGeom.triangleMesh = triMesh;

	PxShape* shape = m_physics->createShape(triGeom, *m_material);
	PxFilterData filterData;
	filterData.word0 = queryFilterWord0;
	shape->setQueryFilterData(filterData);

	actor->attachShape(*shape);
	shape->release();

	m_scene->addActor(*actor);
}

void PhysicsManager::cookConvexMeshFromMemory(irr::scene::IMesh* trimesh, PxRigidStatic*& actor, PxVec3 pos, PxQuat rot, PxVec3 scale)
{
	spdlog::debug("PhysicsManager: Cooking {} mesh buffers as convex compound", trimesh->getMeshBufferCount());

	// Create a single static actor to hold all convex shapes
	actor = m_physics->createRigidStatic(PxTransform(pos, rot));

	for (auto bufferIdx = 0U; bufferIdx < trimesh->getMeshBufferCount(); bufferIdx++)
	{
		auto* mesh = trimesh->getMeshBuffer(bufferIdx);
		const irr::core::matrix4 partTransform = bufferTransform(trimesh, bufferIdx);

		void* verts = mesh->getVertices();
		irr::video::E_VERTEX_TYPE vtype = mesh->getVertexType();

		std::vector<PxVec3> vertices;
		for (auto i = 0U; i < mesh->getVertexCount(); i++)
		{
			irr::core::vector3df p = getVertexPos(verts, vtype, i);
			partTransform.transformVect(p);
			vertices.push_back(PxVec3(p.X * scale.x, p.Y * scale.y, p.Z * scale.z));
		}

		// Validate vertex count
		if (vertices.size() < 4)
		{
			spdlog::warn("PhysicsManager: Buffer {} has only {} vertices (need at least 4 for convex hull), skipping", 
				bufferIdx, vertices.size());
			continue;
		}

		// Cook convex hull for this buffer using absolute vertex positions
		PxConvexMeshDesc convexDesc;
		convexDesc.points.count = static_cast<PxU32>(vertices.size());
		convexDesc.points.stride = sizeof(PxVec3);
		convexDesc.points.data = vertices.data();
		convexDesc.flags = PxConvexFlag::eCOMPUTE_CONVEX | PxConvexFlag::eCHECK_ZERO_AREA_TRIANGLES;
		
		// Validate descriptor before cooking
		if (!convexDesc.isValid())
		{
			spdlog::error("PhysicsManager: Invalid convex mesh descriptor for buffer {}", bufferIdx);
			continue;
		}

		PxDefaultMemoryOutputStream writeBuffer;
		PxConvexMeshCookingResult::Enum result;
		bool status = m_cooking->cookConvexMesh(convexDesc, writeBuffer, &result);
		
		if (!status || result != PxConvexMeshCookingResult::eSUCCESS)
		{
			spdlog::warn("PhysicsManager: Failed to cook convex hull for buffer {} (result: {})", bufferIdx, result);
			continue;
		}

		PxDefaultMemoryInputData readBuffer(writeBuffer.getData(), writeBuffer.getSize());
		PxConvexMesh* convexMesh = m_physics->createConvexMesh(readBuffer);

		// Create shape with identity transform (hull already in correct position)
		PxConvexMeshGeometry convexGeom(convexMesh);
		PxShape* shape = m_physics->createShape(convexGeom, *m_material);

		PxFilterData filterData;
		filterData.word0 = RHG_STATIC;
		shape->setQueryFilterData(filterData);

		// Impact surface of this hull = its buffer's texture. Must be set
		// BEFORE attachShape: a shared shape is not writable once attached.
		// word1 (kind) stays 0, so the static reads as WORLD.
		shape->setSimulationFilterData(PxFilterData(0, 0, 0, bufferSurface(mesh)));

		actor->attachShape(*shape);
		shape->release();

		spdlog::debug("PhysicsManager: Buffer {} - Created convex hull with {} vertices", bufferIdx, vertices.size());
	}

	m_scene->addActor(*actor);

	spdlog::debug("PhysicsManager: Created static compound actor with {} convex shapes", actor->getNbShapes());
}


RaycastData PhysicsManager::raycast(irr::core::vector3df origin, irr::core::vector3df direction, double maxDistance, int group, PxU32 excludeGroups)
{
    RaycastData raycastData;

    // Define what parts of PxRaycastHit we're interested in
	const PxHitFlags outputFlags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;

    PxQueryFilterData filterData = PxQueryFilterData();

	// Structural-world guard: clip-brush shapes carry only RHG_CLIP_* filter
	// words, and all-zero query data would disable filtering and hit them.
	// Masking to the structural groups keeps NPC/script probes off clip
	// brushes.  (Word-AND filtering — unlike the PxQueryFlag attempt below,
	// which selects actor types, not filter groups.)  The full source-type
	// mask API (honoring `group`) is a separate refactor.
	filterData.data.word0 = RHG_STATIC | RHG_DYNAMIC;

	// BUG: PhysX doesn't care what the filter flags are ???
	/*switch (group)
	{
	case RHG_ANY_HIT:
		filterData.flags.set(physx::PxQueryFlag::eANY_HIT);
		break;
	case RHG_DYNAMIC:
		filterData.flags.set(physx::PxQueryFlag::eDYNAMIC);
		break;
	case RHG_NO_BLOCK:
		filterData.flags.set(physx::PxQueryFlag::eNO_BLOCK);
		break;
	case RHG_POSTFILTER:
		filterData.flags.set(physx::PxQueryFlag::ePOSTFILTER);
		break;
	case RHG_PREFILTER:
		filterData.flags.set(physx::PxQueryFlag::ePREFILTER);
		break;
	case RHG_STATIC:
		filterData.flags.set(physx::PxQueryFlag::eSTATIC);
		break;
	default:
		filterData.flags.set(physx::PxQueryFlag::eANY_HIT);
		break;
	}*/
	
	// Opt-in, because it costs a virtual call per candidate shape. PhysX runs
	// the AND equation above FIRST and this callback IN ADDITION to it
	// (NpSceneQueries.cpp:163-170), so nothing the mask already excluded can
	// come back through here.
	ExcludeGroupFilter excludeFilter;
	PxQueryFilterCallback* filterCall = nullptr;

	if (excludeGroups != 0)
	{
		excludeFilter.exclude = excludeGroups;
		filterData.flags |= PxQueryFlag::ePREFILTER;
		filterCall = &excludeFilter;
	}

    raycastData.hit = m_scene->raycast(
        PxVec3(origin.X, origin.Y, origin.Z),
        PxVec3(direction.X, direction.Y, direction.Z),
        PxReal(maxDistance), raycastData.data, outputFlags, filterData, filterCall);

    return raycastData;
}

PxController* PhysicsManager::createCCT(PxCapsuleControllerDesc desc)
{
    PxController* controller = m_cctManager->createController(desc);

	// Tag the capsule like every other dynamic actor so raycasts masked to
	// RHG_STATIC | RHG_DYNAMIC still hit it (its query filter data would
	// otherwise be all zeros and get skipped).
	//
	// RHG_CHARACTER is carried ALONGSIDE RHG_DYNAMIC and never instead of it.
	// Dropping RHG_DYNAMIC here would silently stop every weapon, damage trace
	// and script probe in the game from hitting the player -- the AND equation
	// would no longer match. The extra bit is only ever read by callers that
	// pass it as an EXCLUSION, so adding it cannot change any existing query.
	if (controller && controller->getActor())
	{
		PxShape* shape = nullptr;
		if (controller->getActor()->getNbShapes() > 0 &&
			controller->getActor()->getShapes(&shape, 1) == 1 && shape)
		{
			PxFilterData filterData;
			filterData.word0 = RHG_DYNAMIC | RHG_CHARACTER;
			shape->setQueryFilterData(filterData);
		}
	}
	return controller;
}

void PhysicsManager::saveConfiguration(PhysicsConfiguration configuration)
{
	std::ofstream ofs_physics("config/physics.xml");
	cereal::XMLOutputArchive physics_config(ofs_physics);

	m_configuration = configuration;
	physics_config(configuration);
}

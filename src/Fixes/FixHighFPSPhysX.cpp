#include "Common.hpp"
#include "Features.hpp"
#include "PhysicsBenchKernels.hpp"

#include <intrin.h>

// Read-only probe: record worker threads created by PhysXCore without changing
// the scheduler, task order, affinity, or thread parameters.
static safetyhook::InlineHook PhysXCreateThreadApi{};
static safetyhook::InlineHook PhysXSceneTask{};
static volatile LONG physxThreadLogLock = 0;
static void AppendPhysXThreadLog(const char* line);

static void WINAPI PhysXSceneTask_Hook(void* scene)
{
	LARGE_INTEGER started{}, finished{};
	QueryPerformanceCounter(&started);
	PhysXSceneTask.stdcall<void, void*>(scene);
	QueryPerformanceCounter(&finished);

	const uint64_t elapsedTicks = static_cast<uint64_t>(finished.QuadPart - started.QuadPart);
	if (PhysicsDiagnostics && elapsedTicks)
	{
		static LARGE_INTEGER cachedFrequency{};
		if (!cachedFrequency.QuadPart)
			QueryPerformanceFrequency(&cachedFrequency);
		const double elapsedUs = cachedFrequency.QuadPart > 0
			? static_cast<double>(elapsedTicks) * 1000000.0 / cachedFrequency.QuadPart
			: 0.0;

		// Keep the hot path quiet: only report calls taking at least 0.5 ms.
		if (elapsedUs >= 500.0)
		{
			char line[256]{};
			sprintf_s(line, "physx-task: routine=PhysXCore+0x10E720 tid=%lu scene=%p duration_us=%.1f\\r\\n",
				GetCurrentThreadId(), scene, elapsedUs);
			AppendPhysXThreadLog(line);
		}
	}
}

static void AppendPhysXThreadLog(const char* line)
{
	while (InterlockedCompareExchange(&physxThreadLogLock, 1, 0) != 0)
		Sleep(0);

	const std::string path = SystemHelper::GetModulePath() + "\\MadnessPatch-Physics.log";
	HANDLE file = CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file != INVALID_HANDLE_VALUE)
	{
		DWORD written = 0;
		WriteFile(file, line, static_cast<DWORD>(strlen(line)), &written, nullptr);
		CloseHandle(file);
	}
	InterlockedExchange(&physxThreadLogLock, 0);
}

struct PhysXWorkerStartContext
{
	LPTHREAD_START_ROUTINE originalStart = nullptr;
	LPVOID originalParameter = nullptr;
	const char* moduleName = nullptr;
	uintptr_t startRva = 0;
};

static DWORD WINAPI PhysXWorkerStartProbe(LPVOID raw)
{
	auto* context = static_cast<PhysXWorkerStartContext*>(raw);
	const DWORD tid = GetCurrentThreadId();
	const auto originalStart = context->originalStart;
	const auto originalParameter = context->originalParameter;
	const char* moduleName = context->moduleName;
	const uintptr_t startRva = context->startRva;

	// PhysXCore's worker entry at RVA 0x94B50 treats the parameter as a task
	// object and dispatches its vtable[1] method. Read that target safely so
	// the log identifies the actual task callback, not just the generic stub.
	uintptr_t taskVtable = 0;
	uintptr_t taskCallback = 0;
	SIZE_T bytesRead = 0;
	if (originalParameter &&
		ReadProcessMemory(GetCurrentProcess(), originalParameter, &taskVtable, sizeof(taskVtable), &bytesRead) &&
		bytesRead == sizeof(taskVtable) && taskVtable &&
		ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(taskVtable + sizeof(uintptr_t)),
			&taskCallback, sizeof(taskCallback), &bytesRead) && bytesRead == sizeof(taskCallback))
	{
	}
	else
	{
		taskVtable = 0;
		taskCallback = 0;
	}

	char callbackInfo[96]{};
	if (taskCallback)
	{
		HMODULE physx = GetModuleHandleA("PhysXCore.dll");
		HMODULE apex = GetModuleHandleA("ApexFramework_x86.dll");
		const uintptr_t physxBase = reinterpret_cast<uintptr_t>(physx);
		const uintptr_t apexBase = reinterpret_cast<uintptr_t>(apex);
		if (physx && taskCallback >= physxBase && taskCallback < physxBase + 0x381000)
			sprintf_s(callbackInfo, " callback=PhysXCore+0x%X", static_cast<unsigned>(taskCallback - physxBase));
		else if (apex && taskCallback >= apexBase && taskCallback < apexBase + 0x200000)
			sprintf_s(callbackInfo, " callback=ApexFramework+0x%X", static_cast<unsigned>(taskCallback - apexBase));
		else
			sprintf_s(callbackInfo, " callback=%p", reinterpret_cast<void*>(taskCallback));
	}
	else
	{
		strcpy_s(callbackInfo, " callback=unreadable");
	}

	char line[384]{};
	sprintf_s(line, "physx-thread: worker-enter module=%s start_rva=0x%X tid=%lu parameter=%p%s\\r\\n",
		moduleName, static_cast<unsigned>(startRva), tid, originalParameter, callbackInfo);
	AppendPhysXThreadLog(line);

	LARGE_INTEGER frequency{}, started{}, finished{};
	QueryPerformanceFrequency(&frequency);
	QueryPerformanceCounter(&started);
	delete context;
	const DWORD result = originalStart(originalParameter);
	QueryPerformanceCounter(&finished);
	const double elapsedUs = frequency.QuadPart > 0
		? (static_cast<double>(finished.QuadPart - started.QuadPart) * 1000000.0 / frequency.QuadPart)
		: 0.0;

	sprintf_s(line, "physx-thread: worker-exit tid=%lu callback%s duration_us=%.1f result=0x%08lX\\r\\n",
		tid, callbackInfo, elapsedUs, result);
	AppendPhysXThreadLog(line);
	return result;
}

static volatile LONG physxTaskProbeState = 0;

static void InstallPhysXTaskProbeIfLoaded()
{
	if (InterlockedCompareExchange(&physxTaskProbeState, 1, 0) != 0)
		return;

	HMODULE physx = GetModuleHandleA("PhysXCore.dll");
	if (!physx)
	{
		InterlockedExchange(&physxTaskProbeState, 0);
		return;
	}

	PhysXSceneTask = HookHelper::CreateHook(
		reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(physx) + 0x10E720),
		&PhysXSceneTask_Hook);

	char line[192]{};
	sprintf_s(line, "physx-task: probe install-attempt routine=PhysXCore+0x10E720 base=%p threshold_us=500\\r\\n", physx);
	AppendPhysXThreadLog(line);
}

static HANDLE WINAPI PhysXCreateThread_Hook(
	LPSECURITY_ATTRIBUTES attributes,
	SIZE_T stackSize,
	LPTHREAD_START_ROUTINE startAddress,
	LPVOID parameter,
	DWORD creationFlags,
	LPDWORD threadId)
{
	InstallPhysXTaskProbeIfLoaded();
	const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
	const char* workerModuleName = nullptr;
	uintptr_t workerModuleBase = 0;
	const char* moduleNames[] = { "PhysXCore.dll", "ApexFramework_x86.dll" };
	const uintptr_t start = reinterpret_cast<uintptr_t>(startAddress);
	for (const char* moduleName : moduleNames)
	{
		HMODULE module = GetModuleHandleA(moduleName);
		if (!module)
			continue;
		const uintptr_t base = reinterpret_cast<uintptr_t>(module);
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			continue;
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		if (start >= base && start < base + nt->OptionalHeader.SizeOfImage)
		{
			workerModuleName = moduleName;
			workerModuleBase = base;
			break;
		}
	}

	PhysXWorkerStartContext* context = nullptr;
	LPTHREAD_START_ROUTINE actualStart = startAddress;
	LPVOID actualParameter = parameter;
	if (workerModuleName && PhysicsDiagnostics)
	{
		context = new (std::nothrow) PhysXWorkerStartContext{ startAddress, parameter, workerModuleName, start - workerModuleBase };
		if (context)
		{
			actualStart = &PhysXWorkerStartProbe;
			actualParameter = context;
		}
	}

	HANDLE thread = PhysXCreateThreadApi.stdcall<HANDLE, LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD>(
		attributes, stackSize, actualStart, actualParameter, creationFlags, threadId);
	if (!thread)
		delete context;

	if (PhysicsDiagnostics)
	{
		const char* moduleNames[] = { "PhysXCore.dll", "ApexFramework_x86.dll" };
		for (const char* moduleName : moduleNames)
		{
			HMODULE module = GetModuleHandleA(moduleName);
			if (!module)
				continue;

			const uintptr_t base = reinterpret_cast<uintptr_t>(module);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
				continue;

			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
			const uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
			if (caller < base || caller >= end)
				continue;

			const uintptr_t start = reinterpret_cast<uintptr_t>(startAddress);
			const bool startInModule = start >= base && start < end;
			char line[384]{};
			const DWORD id = thread && threadId ? *threadId : 0u;
			if (startInModule)
			{
				sprintf_s(line,
					"physx-thread: module=%s caller_rva=0x%X start_rva=0x%X stack=0x%llX flags=0x%X tid=%lu result=%s\r\n",
					moduleName, static_cast<unsigned>(caller - base), static_cast<unsigned>(start - base),
					static_cast<unsigned long long>(stackSize), creationFlags, id, thread ? "ok" : "failed");
			}
			else
			{
				sprintf_s(line,
					"physx-thread: module=%s caller_rva=0x%X start_external=%p stack=0x%llX flags=0x%X tid=%lu result=%s\r\n",
					moduleName, static_cast<unsigned>(caller - base), reinterpret_cast<void*>(startAddress),
					static_cast<unsigned long long>(stackSize), creationFlags, id, thread ? "ok" : "failed");
			}
			AppendPhysXThreadLog(line);
			break;
		}
	}

	return thread;
}

static safetyhook::InlineHook PhysXSetAffinityApi{};

static DWORD_PTR WINAPI PhysXSetAffinity_Hook(HANDLE thread, DWORD_PTR affinityMask)
{
	const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
	const DWORD_PTR previousMask = PhysXSetAffinityApi.stdcall<DWORD_PTR, HANDLE, DWORD_PTR>(thread, affinityMask);

	if (PhysicsDiagnostics)
	{
		const char* moduleNames[] = { "PhysXCore.dll", "ApexFramework_x86.dll" };
		for (const char* moduleName : moduleNames)
		{
			HMODULE module = GetModuleHandleA(moduleName);
			if (!module)
				continue;

			const uintptr_t base = reinterpret_cast<uintptr_t>(module);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
				continue;

			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
			const uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
			if (caller < base || caller >= end)
				continue;

			char line[256]{};
			sprintf_s(line,
				"physx-thread: affinity module=%s caller_rva=0x%X tid=%lu mask=0x%08lX previous=0x%08lX result=%s\r\n",
				moduleName, static_cast<unsigned>(caller - base), GetThreadId(thread),
				static_cast<unsigned long>(affinityMask), static_cast<unsigned long>(previousMask),
				previousMask ? "ok" : "failed");
			AppendPhysXThreadLog(line);
			break;
		}
	}

	return previousMask;
}

static void InstallPhysXThreadDiagnostics()
{
	static bool installed = false;
	if (installed || !PhysicsDiagnostics)
		return;
	installed = true;

	PhysXCreateThreadApi = HookHelper::CreateHookAPI(L"kernel32.dll", "CreateThread", &PhysXCreateThread_Hook);
	PhysXSetAffinityApi = HookHelper::CreateHookAPI(L"kernel32.dll", "SetThreadAffinityMask", &PhysXSetAffinity_Hook);

	InstallPhysXTaskProbeIfLoaded();

	const char* moduleNames[] = { "PhysXCore.dll", "ApexFramework_x86.dll" };
	for (const char* moduleName : moduleNames)
	{
		HMODULE module = GetModuleHandleA(moduleName);
		if (!module)
			continue;

		const uintptr_t base = reinterpret_cast<uintptr_t>(module);
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			continue;

		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		char line[224]{};
		sprintf_s(line, "physx-thread: probe installed module=%s base=%p image_size=0x%X timestamp=0x%08X\r\n",
			moduleName, reinterpret_cast<void*>(base), nt->OptionalHeader.SizeOfImage, nt->FileHeader.TimeDateStamp);
		AppendPhysXThreadLog(line);
	}
}

safetyhook::InlineHook GetUnrealWorldTM;
safetyhook::InlineHook ApexBoneWrite;
safetyhook::InlineHook ApexClothWrite;
static safetyhook::InlineHook TickWorldRBPhys{};
static safetyhook::InlineHook AddRBGravAndDamping{};
static safetyhook::InlineHook PhysXParticleSync{};
static safetyhook::InlineHook PhysXParticleTick{};
static safetyhook::InlineHook PhysXEmitterStepSize{};
static safetyhook::InlineHook SkelMeshCPUSkinData{};
static safetyhook::MidHook ragdollInterpInvalidate{};

constexpr float InterpSnapDistSq = 250.0f * 250.0f;
constexpr float RollingSnapDistSq = 2000.0f * 2000.0f; // a rolling step moves the ball up to 60000 units/s without a snap
constexpr double InterpStaleFactor = 4.0;
constexpr double PoseForgetTime = 1.0; // game time
constexpr size_t InterpMaxBodies = 4096;
constexpr size_t InterpMaxChunks = 16384;
constexpr size_t InterpMaxCloth = 256;
constexpr size_t InterpMaxSkelVerts = 65536;
constexpr size_t InterpMaxParticleSystems = 256;
constexpr uint32_t PhysXParticleMaxId = 0xFFFF;
constexpr float PhysXScale = 50.0f; // Unreal units per PhysX unit

// ---- Scene ----

struct GravityActor
{
	AActor* actor = nullptr;
	int32_t index = 0;
	UClass* cls = nullptr;
};

static std::unordered_map<AActor*, GravityActor> gravityActors; // the frame's, for its step
static bool applyingGravity = false;
static float sceneAccumulator = TARGET_FRAME_TIME;
static float sceneLastStepTime = TARGET_FRAME_TIME;
static float sceneDilation = 1.0f; // the last frame's
static float sceneSinceStep = 0.0f; // real time of the frames since the last step
static float sceneDrift = 0.0f; // the game time they ran, over what this frame's dilation makes of them
static uint32_t particleStep = 0;
static float particleAlpha = 1.0f;

static std::atomic<uint64_t> diagWorldCalls{ 0 };
static std::atomic<uint64_t> diagPhysicsSteps{ 0 };
static std::atomic<uint64_t> diagParticleSyncCalls{ 0 };
static std::atomic<uint64_t> diagParticlesFetched{ 0 };
static std::atomic<uint64_t> diagParticleTickCalls{ 0 };
static std::atomic<uint64_t> diagParticlesTicked{ 0 };
static std::atomic<uint64_t> diagParticlesBlended{ 0 };
static std::atomic<uint64_t> diagParticleBlendCalls{ 0 };
static std::atomic<uint64_t> diagParticlePrepQpc{ 0 };
static std::atomic<uint64_t> diagParticleOriginalQpc{ 0 };
static std::atomic<uint64_t> diagParticleRestoreQpc{ 0 };
static std::atomic<uint64_t> diagParticleSyncOriginalQpc{ 0 };
static std::atomic<uint64_t> diagParticleSyncPatchQpc{ 0 };
static std::atomic<uint64_t> diagParticleSyncOriginalMaxQpc{ 0 };
static std::atomic<uint64_t> diagParticleSyncPatchMaxQpc{ 0 };
static std::atomic<uint64_t> diagParticlePrepMaxQpc{ 0 };
static std::atomic<uint64_t> diagParticleOriginalMaxQpc{ 0 };
static std::atomic<uint64_t> diagParticleRestoreMaxQpc{ 0 };
static std::atomic<uint64_t> diagClothCalls{ 0 };
static std::atomic<uint64_t> diagClothVertices{ 0 };
static std::atomic<uint64_t> diagSkinCalls{ 0 };
static std::atomic<uint64_t> diagSkinPositionVertices{ 0 };
static std::atomic<uint64_t> diagSkinNormalVertices{ 0 };
static std::atomic<uint64_t> diagSoftBodyVertices{ 0 };

struct PhysicsDiagSample
{
	ULONGLONG startMs = 0, endMs = 0;
	uint64_t world = 0, steps = 0, syncCalls = 0, fetched = 0;
	uint64_t tickCalls = 0, ticked = 0, blended = 0, blendCalls = 0;
	uint64_t prepQpc = 0, originalQpc = 0, restoreQpc = 0;
	uint64_t syncOriginalQpc = 0, syncPatchQpc = 0;
	uint64_t syncOriginalMaxQpc = 0, syncPatchMaxQpc = 0;
	uint64_t prepMaxQpc = 0, originalMaxQpc = 0, restoreMaxQpc = 0;
	uint64_t clothCalls = 0, clothVerts = 0, skinCalls = 0;
	uint64_t skinPos = 0, skinNorm = 0, softVerts = 0;
};

static constexpr size_t PhysicsDiagHistorySize = 3;
static PhysicsDiagSample physicsDiagHistory[PhysicsDiagHistorySize]{};
static size_t physicsDiagHistoryNext = 0;
static size_t physicsDiagHistoryCount = 0;
static ULONGLONG physicsDiagSampleStart = GetTickCount64();

static uint64_t PhysicsDiagQpc()
{
	LARGE_INTEGER value{};
	QueryPerformanceCounter(&value);
	return static_cast<uint64_t>(value.QuadPart);
}

static void PhysicsDiagRecordMax(std::atomic<uint64_t>& target, uint64_t value)
{
	uint64_t current = target.load(std::memory_order_relaxed);
	while (current < value && !target.compare_exchange_weak(current, value, std::memory_order_relaxed))
	{
	}
}

static PhysicsDiagSample TakePhysicsDiagSample(ULONGLONG now)
{
	PhysicsDiagSample sample{};
	sample.startMs = physicsDiagSampleStart;
	sample.endMs = now;
	physicsDiagSampleStart = now;

	sample.world = diagWorldCalls.exchange(0, std::memory_order_relaxed);
	sample.steps = diagPhysicsSteps.exchange(0, std::memory_order_relaxed);
	sample.syncCalls = diagParticleSyncCalls.exchange(0, std::memory_order_relaxed);
	sample.fetched = diagParticlesFetched.exchange(0, std::memory_order_relaxed);
	sample.tickCalls = diagParticleTickCalls.exchange(0, std::memory_order_relaxed);
	sample.ticked = diagParticlesTicked.exchange(0, std::memory_order_relaxed);
	sample.blended = diagParticlesBlended.exchange(0, std::memory_order_relaxed);
	sample.blendCalls = diagParticleBlendCalls.exchange(0, std::memory_order_relaxed);
	sample.prepQpc = diagParticlePrepQpc.exchange(0, std::memory_order_relaxed);
	sample.originalQpc = diagParticleOriginalQpc.exchange(0, std::memory_order_relaxed);
	sample.restoreQpc = diagParticleRestoreQpc.exchange(0, std::memory_order_relaxed);
	sample.syncOriginalQpc = diagParticleSyncOriginalQpc.exchange(0, std::memory_order_relaxed);
	sample.syncPatchQpc = diagParticleSyncPatchQpc.exchange(0, std::memory_order_relaxed);
	sample.syncOriginalMaxQpc = diagParticleSyncOriginalMaxQpc.exchange(0, std::memory_order_relaxed);
	sample.syncPatchMaxQpc = diagParticleSyncPatchMaxQpc.exchange(0, std::memory_order_relaxed);
	sample.prepMaxQpc = diagParticlePrepMaxQpc.exchange(0, std::memory_order_relaxed);
	sample.originalMaxQpc = diagParticleOriginalMaxQpc.exchange(0, std::memory_order_relaxed);
	sample.restoreMaxQpc = diagParticleRestoreMaxQpc.exchange(0, std::memory_order_relaxed);
	sample.clothCalls = diagClothCalls.exchange(0, std::memory_order_relaxed);
	sample.clothVerts = diagClothVertices.exchange(0, std::memory_order_relaxed);
	sample.skinCalls = diagSkinCalls.exchange(0, std::memory_order_relaxed);
	sample.skinPos = diagSkinPositionVertices.exchange(0, std::memory_order_relaxed);
	sample.skinNorm = diagSkinNormalVertices.exchange(0, std::memory_order_relaxed);
	sample.softVerts = diagSoftBodyVertices.exchange(0, std::memory_order_relaxed);
	return sample;
}

static void SamplePhysicsDiagnostics(ULONGLONG now)
{
	if (now - physicsDiagSampleStart < 1000)
		return;

	PhysicsDiagSample sample = TakePhysicsDiagSample(now);
	physicsDiagHistory[physicsDiagHistoryNext] = sample;
	physicsDiagHistoryNext = (physicsDiagHistoryNext + 1) % PhysicsDiagHistorySize;
	physicsDiagHistoryCount = std::min(physicsDiagHistoryCount + 1, PhysicsDiagHistorySize);
}

static void AppendPhysicsDiagLine(std::string& output, const char* label, const PhysicsDiagSample& s)
{
	LARGE_INTEGER frequency{};
	QueryPerformanceFrequency(&frequency);
	const double qpcToUs = frequency.QuadPart > 0 ? 1000000.0 / static_cast<double>(frequency.QuadPart) : 0.0;
	const double prepUs = s.prepQpc * qpcToUs;
	const double originalUs = s.originalQpc * qpcToUs;
	const double restoreUs = s.restoreQpc * qpcToUs;
	const double syncOriginalUs = s.syncOriginalQpc * qpcToUs;
	const double syncPatchUs = s.syncPatchQpc * qpcToUs;
	const double syncOriginalMaxUs = s.syncOriginalMaxQpc * qpcToUs;
	const double syncPatchMaxUs = s.syncPatchMaxQpc * qpcToUs;
	const double prepMaxUs = s.prepMaxQpc * qpcToUs;
	const double originalMaxUs = s.originalMaxQpc * qpcToUs;
	const double restoreMaxUs = s.restoreMaxQpc * qpcToUs;
	const double avgOriginalUs = s.tickCalls ? originalUs / s.tickCalls : 0.0;
	const double avgPrepUs = s.blendCalls ? prepUs / s.blendCalls : 0.0;
	const double avgRestoreUs = s.blendCalls ? restoreUs / s.blendCalls : 0.0;

	char line[1200];
	const int length = sprintf_s(line,
		"%s interval=%llums world=%llu steps=%llu | particle_sync=%llu fetched=%llu particle_tick=%llu ticked=%llu blended=%llu blend_calls=%llu | particle_time_us: sync_original=%.1f (max %.1f) sync_patch=%.1f (max %.1f) | tick_prep=%.1f (avg %.2f/call max %.1f) tick_original=%.1f (avg %.2f/call max %.1f) tick_restore=%.1f (avg %.2f/call max %.1f) | cloth_calls=%llu cloth_vertices=%llu | skin_calls=%llu cloth_pos_vertices=%llu cloth_normal_vertices=%llu softbody_vertices=%llu\r\n",
		label,
		static_cast<unsigned long long>(s.endMs - s.startMs),
		static_cast<unsigned long long>(s.world),
		static_cast<unsigned long long>(s.steps),
		static_cast<unsigned long long>(s.syncCalls),
		static_cast<unsigned long long>(s.fetched),
		static_cast<unsigned long long>(s.tickCalls),
		static_cast<unsigned long long>(s.ticked),
		static_cast<unsigned long long>(s.blended),
		static_cast<unsigned long long>(s.blendCalls),
		syncOriginalUs, syncOriginalMaxUs, syncPatchUs, syncPatchMaxUs,
		prepUs, avgPrepUs, prepMaxUs, originalUs, avgOriginalUs, originalMaxUs,
		restoreUs, avgRestoreUs, restoreMaxUs,
		static_cast<unsigned long long>(s.clothCalls),
		static_cast<unsigned long long>(s.clothVerts),
		static_cast<unsigned long long>(s.skinCalls),
		static_cast<unsigned long long>(s.skinPos),
		static_cast<unsigned long long>(s.skinNorm),
		static_cast<unsigned long long>(s.softVerts));

	if (length > 0)
		output.append(line, static_cast<size_t>(length));
}

static void WritePhysicsDiagnosticsSnapshot(ULONGLONG now)
{
	// Preserve the unfinished interval too, so the snapshot reaches right up to the key press.
	PhysicsDiagSample current = TakePhysicsDiagSample(now);

	std::string output;
	output.reserve(8192);
	char header[160];
	const int headerLength = sprintf_s(header,
		"\r\n=== USER SNAPSHOT: F10 pressed at %llu ms (history: previous ~3 seconds) ===\r\n",
		static_cast<unsigned long long>(now));
	if (headerLength > 0)
		output.append(header, static_cast<size_t>(headerLength));

	const size_t first = (physicsDiagHistoryNext + PhysicsDiagHistorySize - physicsDiagHistoryCount) % PhysicsDiagHistorySize;
	for (size_t i = 0; i < physicsDiagHistoryCount; i++)
	{
		char label[32];
		sprintf_s(label, "history[-%llu]", static_cast<unsigned long long>(physicsDiagHistoryCount - i));
		AppendPhysicsDiagLine(output, label, physicsDiagHistory[(first + i) % PhysicsDiagHistorySize]);
	}

	if (current.endMs > current.startMs)
		AppendPhysicsDiagLine(output, "pressed_interval", current);

	const std::string path = SystemHelper::GetModulePath() + "\\MadnessPatch-Physics.log";
	HANDLE file = CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file != INVALID_HANDLE_VALUE)
	{
		DWORD written = 0;
		WriteFile(file, output.data(), static_cast<DWORD>(output.size()), &written, nullptr);
		CloseHandle(file);
	}
}

static void HandlePhysicsDiagnosticsHotkey()
{
	if (!PhysicsDiagnostics)
		return;

	static bool wasDown = false;
	const bool isDown = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
	const ULONGLONG now = GetTickCount64();

	SamplePhysicsDiagnostics(now);
	if (isDown && !wasDown)
		WritePhysicsDiagnosticsSnapshot(now);

	wasDown = isDown;
}

static bool StillThere(const GravityActor& g)
{
	TArray<UObject*>* objects = UObject::GObjObjects();
	return objects && g.index >= 0 && g.index < objects->size() && objects->at(g.index) == g.actor && g.actor->Class == g.cls && !g.actor->bDeleteMe && g.actor->Physics == EPhysics::PHYS_RigidBody;
}

static void ApplyGravity()
{
	applyingGravity = true;
	for (const auto& [actor, g] : gravityActors)
	{
		if (StillThere(g))
		{
			AddRBGravAndDamping.unsafe_thiscall<void>(actor);
		}
	}
	applyingGravity = false;
	gravityActors.clear();
}

static void __fastcall AddRBGravAndDamping_Hook(AActor* actor, void*)
{
	if (!g_State.physSceneStepped || applyingGravity || !actor)
	{
		AddRBGravAndDamping.unsafe_thiscall<void>(actor);
		return;
	}

	gravityActors.try_emplace(actor, GravityActor{ actor, actor->ObjectInternalInteger, actor->Class });
}

static void __fastcall TickWorldRBPhys_Hook(UWorld* world, void*, float DeltaSeconds)
{
	if (PhysicsDiagnostics)
	{
		diagWorldCalls.fetch_add(1, std::memory_order_relaxed);
		HandlePhysicsDiagnosticsHotkey();
	}
	bool rolling = BeforeRBPhysTick();
	particleStep = g_State.physSceneStep;
	particleAlpha = g_State.physSceneAlpha;

	double frameClock = g_State.physClock;
	if (DeltaSeconds > 0.0f)
	{
		g_State.physClock += DeltaSeconds;
	}

	AAlicePlayerController* pc = g_State.AlicePlayerController;
	float timeDilation = pc && pc->WorldInfo ? pc->WorldInfo->TimeDilation : 0.0f;
	bool stepped = (rolling ? FixHighFPSMovementsPhysics : FixHighFPSPhysX) && AddRBGravAndDamping && timeDilation * TARGET_FRAME_TIME >= MIN_WORLD_FRAME_TIME;
	if (!stepped)
	{
		HoldRollingPushes(false, false);
		if (g_State.physSceneStepped)
		{
			g_State.physSceneStepped = false;
			g_State.physSceneAlpha = 1.0f;
			ApplyGravity();
		}

		TickWorldRBPhys.unsafe_thiscall<void>(world, DeltaSeconds);
		return;
	}

	if (!g_State.physSceneStepped)
	{
		g_State.physSceneStepped = true;
		sceneAccumulator = TARGET_FRAME_TIME;
		sceneLastStepTime = TARGET_FRAME_TIME;
		sceneDilation = timeDilation;
		sceneSinceStep = 0.0f;
		sceneDrift = 0.0f;
	}

	float gameTime = 0.0f;
	int steps = 0;
	if (DeltaSeconds > 0.0f) // zero while the world only ticks the players
	{
		const float frameTime = DeltaSeconds / timeDilation;

		if (timeDilation != sceneDilation)
		{
			sceneDrift += sceneSinceStep * (sceneDilation - timeDilation);
			sceneDilation = timeDilation;
		}

		steps = RunTargetSteps(sceneAccumulator, frameTime, DeltaSeconds, timeDilation, [&](const TargetStep& step)
		{
			gameTime += step.landed ? step.gameTime : std::max(step.gameTime + sceneDrift, 0.0f);
			sceneDrift = 0.0f;
			sceneLastStepTime = step.realTime;
			return true;
		});
		sceneSinceStep = steps > 0 ? 0.0f : sceneSinceStep + frameTime;
	}

	if (PhysicsDiagnostics && steps > 0)
		diagPhysicsSteps.fetch_add(static_cast<uint64_t>(steps), std::memory_order_relaxed);

	if (steps > 0)
	{
		g_State.physSceneReleaseSince = frameClock;
		g_State.physSceneReleasing = true;
	}

	HoldRollingPushes(true, steps > 0);
	g_State.physSceneReleasing = false;

	if (steps > 0)
	{
		ApplyGravity();
		g_State.physSceneStep++;
		g_State.physSceneStepClock = g_State.physClock;
	}

	gravityActors.clear(); // a frame without a step makes none
	TickWorldRBPhys.unsafe_thiscall<void>(world, gameTime);
	g_State.physSceneAlpha = std::clamp(1.0f - (TARGET_FRAME_TIME - sceneAccumulator) / sceneLastStepTime, 0.0f, 1.0f);
}

// ---- Poses ----

struct BodyPoseState
{
	FVector prevPos, currPos;
	FQuat prevQuat, currQuat;
	double lastSeen = 0.0;
	float lastMoveSq = 0.0f;
	uint32_t step = 0; // the scene step that moved it last
	bool primed = false;
};
static std::unordered_map<uintptr_t, BodyPoseState> bodyPoses;
static std::unordered_map<uintptr_t, BodyPoseState> chunkPoses;
static double bodyPurge = 0.0, chunkPurge = 0.0;

struct ClothPoseState
{
	std::vector<float> prev, curr, scratch[2];
	int flip = 0;
	double lastSeen = 0.0;
	uint32_t step = 0;
	bool primed = false;
};
static std::unordered_map<uintptr_t, ClothPoseState> clothPoses;
static double clothPurge = 0.0;
static std::unordered_map<uintptr_t, ClothPoseState> skelClothPoses;
static double skelClothPurge = 0.0;

template <typename Map>
static void PurgePoses(Map& poses, double& lastPurge, size_t maxPoses)
{
	double now = g_State.physClock;
	if (now >= lastPurge && now - lastPurge < PoseForgetTime && poses.size() <= maxPoses)
		return;

	lastPurge = now;
	for (auto it = poses.begin(); it != poses.end();)
	{
		if (now < it->second.lastSeen || now - it->second.lastSeen > PoseForgetTime)
		{
			it = poses.erase(it);
		}
		else
		{
			++it;
		}
	}

	if (poses.size() > maxPoses)
	{
		poses.clear();
	}
}

static inline FQuat QuatFromAxes(const FVector& x, const FVector& y, const FVector& z)
{
	FQuat q;
	float trace = x.X + y.Y + z.Z;
	if (trace > 0.0f)
	{
		float s = sqrtf(trace + 1.0f) * 2.0f;
		q.W = 0.25f * s;
		q.X = (y.Z - z.Y) / s;
		q.Y = (z.X - x.Z) / s;
		q.Z = (x.Y - y.X) / s;
	}
	else if (x.X > y.Y && x.X > z.Z)
	{
		float s = sqrtf(1.0f + x.X - y.Y - z.Z) * 2.0f;
		q.W = (y.Z - z.Y) / s;
		q.X = 0.25f * s;
		q.Y = (y.X + x.Y) / s;
		q.Z = (z.X + x.Z) / s;
	}
	else if (y.Y > z.Z)
	{
		float s = sqrtf(1.0f + y.Y - x.X - z.Z) * 2.0f;
		q.W = (z.X - x.Z) / s;
		q.X = (y.X + x.Y) / s;
		q.Y = 0.25f * s;
		q.Z = (z.Y + y.Z) / s;
	}
	else
	{
		float s = sqrtf(1.0f + z.Z - x.X - y.Y) * 2.0f;
		q.W = (x.Y - y.X) / s;
		q.X = (z.X + x.Z) / s;
		q.Y = (z.Y + y.Z) / s;
		q.Z = 0.25f * s;
	}

	return q;
}

static inline void QuatToAxes(const FQuat& q, FVector& x, FVector& y, FVector& z)
{
	x = FVector(1.0f - 2.0f * (q.Y * q.Y + q.Z * q.Z), 2.0f * (q.X * q.Y + q.W * q.Z), 2.0f * (q.X * q.Z - q.W * q.Y));
	y = FVector(2.0f * (q.X * q.Y - q.W * q.Z), 1.0f - 2.0f * (q.X * q.X + q.Z * q.Z), 2.0f * (q.Y * q.Z + q.W * q.X));
	z = FVector(2.0f * (q.X * q.Z + q.W * q.Y), 2.0f * (q.Y * q.Z - q.W * q.X), 1.0f - 2.0f * (q.X * q.X + q.Y * q.Y));
}

static inline FQuat QuatNlerp(const FQuat& a, const FQuat& b, float t)
{
	float dot = a.X * b.X + a.Y * b.Y + a.Z * b.Z + a.W * b.W;
	float s = dot < 0.0f ? -t : t;
	FQuat q(a.X * (1.0f - t) + b.X * s, a.Y * (1.0f - t) + b.Y * s, a.Z * (1.0f - t) + b.Z * s, a.W * (1.0f - t) + b.W * s);

	if (!q.Normalize())
	{
		q = FQuat();
	}

	return q;
}

static inline FQuat QuatSlerp(const FQuat& a, const FQuat& b, float t)
{
	float dot = a.X * b.X + a.Y * b.Y + a.Z * b.Z + a.W * b.W;
	const float sign = dot < 0.0f ? -1.0f : 1.0f;
	dot = fabsf(dot);
	if (dot > 0.9995f)
		return QuatNlerp(a, b, t);

	const float angle = acosf(dot);
	const float inv = 1.0f / sinf(angle);
	const float wa = sinf((1.0f - t) * angle) * inv;
	const float wb = sinf(t * angle) * inv * sign;
	FQuat q(a.X * wa + b.X * wb, a.Y * wa + b.Y * wb, a.Z * wa + b.Z * wb, a.W * wa + b.W * wb);

	if (!q.Normalize())
	{
		q = FQuat();
	}

	return q;
}

static bool TrackPose(BodyPoseState& st, const FVector& pos, const FQuat& quat, float snapDistSq)
{
	double now = g_State.physClock;
	bool stale = st.primed && (now - st.lastSeen) > TARGET_FRAME_TIME * InterpStaleFactor;
	st.lastSeen = now;

	if (!st.primed || stale)
	{
		st.prevPos = pos;
		st.currPos = pos;
		st.prevQuat = quat;
		st.currQuat = quat;
		st.step = g_State.physSceneStep - 1;
		st.lastMoveSq = 0.0f;
		st.primed = true;
		return false;
	}

	if (st.currPos == pos && st.currQuat == quat)
		return false;

	float moveSq = FVector::DistSquared(st.currPos, pos);
	bool snap = moveSq > snapDistSq && moveSq > 4.0f * st.lastMoveSq; 
	st.lastMoveSq = moveSq;
	if (snap)
	{
		st.prevPos = pos;
		st.prevQuat = quat;
	}
	else
	{
		st.prevPos = st.currPos;
		st.prevQuat = st.currQuat;
	}

	st.currPos = pos;
	st.currQuat = quat;
	return true;
}

static float SceneBlend(uint32_t& step, bool changed, double lastSeen)
{
	if (!changed)
		return step == g_State.physSceneStep ? g_State.physSceneAlpha : 1.0f;

	if (step == g_State.physSceneStep || lastSeen > g_State.physSceneStepClock)
		return -1.0f;

	step = g_State.physSceneStep;
	return g_State.physSceneAlpha;
}

constexpr float RollingHiddenTurnCos = 0.9238795f; // cos(22.5 deg)

static float BodyPoseAlpha(BodyPoseState& st, const FVector& pos, const FQuat& quat)
{
	if (g_State.physSceneReleasing && st.primed && st.lastSeen >= g_State.physSceneReleaseSince && FVector::DistSquared(st.currPos, pos) <= InterpSnapDistSq && fabsf(st.currQuat.X * quat.X + st.currQuat.Y * quat.Y + st.currQuat.Z * quat.Z + st.currQuat.W * quat.W) >= RollingHiddenTurnCos)
	{
		// set by the step's own calls before it simulates (a head switch holding the ball): never shown at 30fps
		return SceneBlend(st.step, false, st.lastSeen);
	}

	double lastSeen = st.lastSeen;
	bool changed = TrackPose(st, pos, quat, g_State.rollingMode ? RollingSnapDistSq : InterpSnapDistSq);
	float alpha = SceneBlend(st.step, changed, lastSeen);
	if (alpha >= 0.0f)
		return alpha;

	st.prevPos = st.currPos;
	st.prevQuat = st.currQuat;
	return 1.0f;
}

static FMatrix* __fastcall GetUnrealWorldTM_Hook(URB_BodyInstance* thisPtr, int, FMatrix* outM)
{
	GetUnrealWorldTM.unsafe_thiscall<FMatrix*>(thisPtr, outM);

	uintptr_t key = thisPtr->BodyData.Dummy; // NxActor*
	if (!key || !g_State.physSceneStepped)
		return outM;

	FVector pos(outM->WPlane.X, outM->WPlane.Y, outM->WPlane.Z);
	FQuat quat = QuatFromAxes(outM->XPlane, outM->YPlane, outM->ZPlane);

	PurgePoses(bodyPoses, bodyPurge, InterpMaxBodies);
	BodyPoseState& st = bodyPoses[key];
	const float alpha = BodyPoseAlpha(st, pos, quat);

	FVector p = st.prevPos + (st.currPos - st.prevPos) * alpha;
	outM->WPlane.X = p.X;
	outM->WPlane.Y = p.Y;
	outM->WPlane.Z = p.Z;

	FVector ax, ay, az;
	QuatToAxes(QuatSlerp(st.prevQuat, st.currQuat, alpha), ax, ay, az);
	static_cast<FVector&>(outM->XPlane) = ax;
	static_cast<FVector&>(outM->YPlane) = ay;
	static_cast<FVector&>(outM->ZPlane) = az;

	return outM;
}

static void OnRagdollTransition(safetyhook::Context& ctx)
{
	const uintptr_t actorAddr = (Addresses::GetBuild() == GameBuild::Current) ? ctx.esi : ctx.edi;

	auto* dropActor = reinterpret_cast<AAliceGameDropActor*>(actorAddr);
	if (!dropActor) return;

	USkeletalMeshComponent* skelComp = dropActor->SkelComp;
	if (!skelComp) return;

	UPhysicsAssetInstance* inst = skelComp->PhysicsAssetInstance;
	if (!inst) return;

	const TArray<URB_BodyInstance*>& bodies = inst->Bodies;
	const int32_t numBodies = bodies.size();
	if (!bodies.data() || numBodies <= 0 || numBodies > 512) return;

	for (int32_t i = 0; i < numBodies; i++)
	{
		URB_BodyInstance* body = bodies[i];
		if (body && body->BodyData.Dummy)
		{
			bodyPoses.erase(body->BodyData.Dummy);
		}
	}
}

static void __fastcall ApexBoneWrite_Hook(uint32_t* thisPtr, int, int* data, uint32_t firstBone, uint32_t numBones)
{
	ApexBoneWrite.unsafe_thiscall<void>(thisPtr, data, firstBone, numBones);

	float* poses = reinterpret_cast<float*>(thisPtr[1]);
	uint32_t maxBones = thisPtr[2];
	if (!poses || numBones > maxBones || firstBone > maxBones - numBones || !g_State.physSceneStepped)
		return;

	PurgePoses(chunkPoses, chunkPurge, InterpMaxChunks);

	for (uint32_t i = 0; i < numBones; i++)
	{
		float* f = poses + (firstBone + i) * 12;

		FVector pos(f[3], f[7], f[11]);

		FVector ax(f[0], f[4], f[8]);
		FVector ay(f[1], f[5], f[9]);
		FVector az(f[2], f[6], f[10]);
		float sx = ax.Size(), sy = ay.Size(), sz = az.Size();
		if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f)
			continue;

		ax /= sx;
		ay /= sy;
		az /= sz;

		float det = ax | (ay ^ az);
		bool rotOk = det > 0.5f;

		FQuat quat = rotOk ? QuatFromAxes(ax, ay, az) : FQuat();

		BodyPoseState& st = chunkPoses[reinterpret_cast<uintptr_t>(f)];
		const float alpha = BodyPoseAlpha(st, pos, quat);

		FVector p = st.prevPos + (st.currPos - st.prevPos) * alpha;
		f[3] = p.X;
		f[7] = p.Y;
		f[11] = p.Z;

		if (!rotOk)
			continue;

		QuatToAxes(QuatSlerp(st.prevQuat, st.currQuat, alpha), ax, ay, az);

		// rebuild the 3x3 with each column's original scale restored
		f[0] = ax.X * sx;
		f[4] = ax.Y * sx;
		f[8] = ax.Z * sx;
		f[1] = ay.X * sy;
		f[5] = ay.Y * sy;
		f[9] = ay.Z * sy;
		f[2] = az.X * sz;
		f[6] = az.Y * sz;
		f[10] = az.Z * sz;
	}
}

static void __fastcall ApexClothWrite_Hook(uint32_t* thisPtr, int, uint8_t* data, uint32_t firstVertex, uint32_t numVerts)
{
	if (PhysicsDiagnostics)
	{
		diagClothCalls.fetch_add(1, std::memory_order_relaxed);
		diagClothVertices.fetch_add(numVerts, std::memory_order_relaxed);
	}
	float* srcPos = *reinterpret_cast<float**>(data);
	uint32_t srcStride = *reinterpret_cast<uint32_t*>(data + 4);
	uint32_t maxVerts = thisPtr[8];

	if (!srcPos || srcStride < 12 || firstVertex != 0 || !numVerts || numVerts > maxVerts || maxVerts > 4096 || !g_State.physSceneStepped)
	{
		ApexClothWrite.unsafe_thiscall<void>(thisPtr, data, firstVertex, numVerts);
		return;
	}

	PurgePoses(clothPoses, clothPurge, InterpMaxCloth);

	ClothPoseState& st = clothPoses[reinterpret_cast<uintptr_t>(thisPtr)];
	double now = g_State.physClock;

	if (st.curr.size() != numVerts * 3)
	{
		st.prev.assign(numVerts * 3, 0.0f);
		st.curr.assign(numVerts * 3, 0.0f);
		st.scratch[0].assign(numVerts * 3, 0.0f);
		st.scratch[1].assign(numVerts * 3, 0.0f);
		st.primed = false;
	}

	const uint8_t* src = reinterpret_cast<const uint8_t*>(srcPos);

	bool changed = false;
	for (uint32_t i = 0; i < numVerts; i++)
	{
		const float* v = reinterpret_cast<const float*>(src + i * srcStride);
		const float* c = &st.curr[i * 3];

		if (c[0] != v[0] || c[1] != v[1] || c[2] != v[2]) // bit-identical until a sim step ran
		{
			changed = true;
			break;
		}
	}

	bool stale = st.primed && (now - st.lastSeen) > TARGET_FRAME_TIME * InterpStaleFactor;
	const double lastSeen = st.lastSeen;
	st.lastSeen = now;

	if (!st.primed || stale)
	{
		for (uint32_t i = 0; i < numVerts; i++)
		{
			memcpy(&st.curr[i * 3], src + i * srcStride, 12);
		}

		st.prev = st.curr;
		st.step = g_State.physSceneStep - 1;
		st.primed = true;

		ApexClothWrite.unsafe_thiscall<void>(thisPtr, data, firstVertex, numVerts);
		return;
	}

	if (changed)
	{
		const float* v0 = reinterpret_cast<const float*>(src);
		float dx = st.curr[0] - v0[0], dy = st.curr[1] - v0[1], dz = st.curr[2] - v0[2];
		bool snap = dx * dx + dy * dy + dz * dz > 25.0f;

		if (!snap)
		{
			st.prev = st.curr;
		}

		for (uint32_t i = 0; i < numVerts; i++)
		{
			memcpy(&st.curr[i * 3], src + i * srcStride, 12);
		}

		if (snap)
		{
			st.prev = st.curr;
		}
	}

	float alpha = SceneBlend(st.step, changed, lastSeen);
	if (alpha < 0.0f)
	{
		st.prev = st.curr;
		alpha = 1.0f;
	}

	// At full blend the source buffer already contains st.curr. Avoid copying
	// every vertex into the scratch buffer when the interpolated result is identical.
	if (alpha >= 1.0f)
	{
		ApexClothWrite.unsafe_thiscall<void>(thisPtr, data, firstVertex, numVerts);
		return;
	}

	std::vector<float>& out = st.scratch[st.flip];
	st.flip ^= 1;

	PhysicsBench::InterpolateFloat3(st.prev.data(), st.curr.data(), alpha, out.data(), static_cast<size_t>(numVerts) * 3);

	*reinterpret_cast<float**>(data) = out.data();
	*reinterpret_cast<uint32_t*>(data + 4) = 12;

	ApexClothWrite.unsafe_thiscall<void>(thisPtr, data, firstVertex, numVerts);

	*reinterpret_cast<float**>(data) = srcPos;
	*reinterpret_cast<uint32_t*>(data + 4) = srcStride;
}

static bool BlendSkelVerts(TArray<FVector>& verts, bool normals)
{
	const int32_t num = verts.size();
	if (!verts.data() || num <= 0 || num > static_cast<int32_t>(InterpMaxSkelVerts))
		return false;

	FVector* v = &verts[0];

	PurgePoses(skelClothPoses, skelClothPurge, InterpMaxCloth);

	ClothPoseState& st = skelClothPoses[reinterpret_cast<uintptr_t>(v)];
	double now = g_State.physClock;
	const size_t numFloats = static_cast<size_t>(num) * 3;
	const float* src = reinterpret_cast<const float*>(v);

	if (st.curr.size() != numFloats)
	{
		st.prev.assign(numFloats, 0.0f);
		st.curr.assign(numFloats, 0.0f);
		st.primed = false;
	}

	const bool changed = memcmp(st.curr.data(), src, numFloats * sizeof(float)) != 0; // bit-identical until a sim step ran
	bool stale = st.primed && (now - st.lastSeen) > TARGET_FRAME_TIME * InterpStaleFactor;
	const double lastSeen = st.lastSeen;
	st.lastSeen = now;

	if (!st.primed || stale)
	{
		memcpy(st.curr.data(), src, numFloats * sizeof(float));
		st.prev = st.curr;
		st.step = g_State.physSceneStep - 1;
		st.primed = true;
		return false;
	}

	if (changed)
	{
		float dx = st.curr[0] - src[0], dy = st.curr[1] - src[1], dz = st.curr[2] - src[2];
		bool snap = !normals && dx * dx + dy * dy + dz * dz > 25.0f;

		memcpy(st.prev.data(), st.curr.data(), numFloats * sizeof(float));
		memcpy(st.curr.data(), src, numFloats * sizeof(float));

		if (snap)
		{
			st.prev = st.curr;
		}
	}

	float alpha = SceneBlend(st.step, changed, lastSeen);
	if (alpha < 0.0f)
	{
		st.prev = st.curr;
		return false;
	}

	if (alpha >= 1.0f)
		return false;

	float* out = reinterpret_cast<float*>(v);
	for (size_t i = 0; i < numFloats; i++)
	{
		out[i] = st.prev[i] + (st.curr[i] - st.prev[i]) * alpha;
	}

	if (normals)
	{
		for (int32_t i = 0; i < num; i++)
		{
			v[i].Normalize();
		}
	}

	return true;
}

static void RestoreSkelVerts(TArray<FVector>& verts)
{
	auto it = skelClothPoses.find(reinterpret_cast<uintptr_t>(verts.data()));
	if (it != skelClothPoses.end() && verts.size() > 0 && it->second.curr.size() == static_cast<size_t>(verts.size()) * 3)
	{
		memcpy(reinterpret_cast<float*>(&verts[0]), it->second.curr.data(), it->second.curr.size() * sizeof(float));
	}
}

static void* __fastcall SkelMeshCPUSkinData_Hook(void* dynamicData, void*, USkeletalMeshComponent* skelComp, int32_t lodIndex, void* activeMorphs, void* decalRequiredBones)
{
	if (PhysicsDiagnostics)
		diagSkinCalls.fetch_add(1, std::memory_order_relaxed);
	if (!skelComp || !g_State.physSceneStepped)
		return SkelMeshCPUSkinData.unsafe_thiscall<void*>(dynamicData, skelComp, lodIndex, activeMorphs, decalRequiredBones);

	if (PhysicsDiagnostics)
	{
		diagSkinPositionVertices.fetch_add(skelComp->ClothMeshPosData.size(), std::memory_order_relaxed);
		diagSkinNormalVertices.fetch_add(skelComp->ClothMeshNormalData.size(), std::memory_order_relaxed);
		diagSoftBodyVertices.fetch_add(skelComp->SoftBodyTetraPosData.size(), std::memory_order_relaxed);
	}

	const bool cloth = skelComp->ClothSim.Dummy && BlendSkelVerts(skelComp->ClothMeshPosData, false);
	const bool clothNormals = skelComp->ClothSim.Dummy && skelComp->ClothMeshNormalData.size() == skelComp->ClothMeshPosData.size() && BlendSkelVerts(skelComp->ClothMeshNormalData, true);
	const bool softBody = skelComp->SoftBodySim.Dummy && BlendSkelVerts(skelComp->SoftBodyTetraPosData, false);

	void* result = SkelMeshCPUSkinData.unsafe_thiscall<void*>(dynamicData, skelComp, lodIndex, activeMorphs, decalRequiredBones);

	if (cloth) RestoreSkelVerts(skelComp->ClothMeshPosData);
	if (clothNormals) RestoreSkelVerts(skelComp->ClothMeshNormalData);
	if (softBody) RestoreSkelVerts(skelComp->SoftBodyTetraPosData);

	return result;
}

// ---- Particles ----

struct PhysXParticle
{
	FVector Pos;
	FVector Vel;
	float Density;
	uint32_t Id;
	uint32_t Flags;
};
static_assert(sizeof(PhysXParticle) == 36);

struct ParticlePose
{
	FVector prev, curr;
	FVector prevVel, currVel;
	uint32_t step = 0;
	bool added = false;
};

struct ParticleSystemPoses
{
	std::vector<ParticlePose> poses; // by particle id
	uint32_t fluid = 0;
	uint32_t step = 0;
	int32_t stepped = 0; // the particles of the last data, ahead of the ones added since
	double lastSeen = 0.0;
};
static std::unordered_map<uintptr_t, ParticleSystemPoses> particlePoses;
static double particlePurge = 0.0;
static std::vector<int32_t> blendedParticles;

static ParticlePose* ParticlePoseOf(ParticleSystemPoses& st, uint32_t id)
{
	if (id > PhysXParticleMaxId)
		return nullptr;

	if (id >= st.poses.size())
	{
		st.poses.resize(id + 1);
	}

	return &st.poses[id];
}

static void __fastcall PhysXParticleSync_Hook(uint32_t* psys, void*)
{
	const bool diagnostics = PhysicsDiagnostics;
	const int32_t fetched = static_cast<int32_t>(psys[11]);
	if (diagnostics)
	{
		diagParticleSyncCalls.fetch_add(1, std::memory_order_relaxed);
		if (fetched > 0) diagParticlesFetched.fetch_add(static_cast<uint64_t>(fetched), std::memory_order_relaxed);
	}
	const uint64_t originalStart = diagnostics ? PhysicsDiagQpc() : 0;
	PhysXParticleSync.unsafe_thiscall<void>(psys);
	if (diagnostics)
	{
		const uint64_t elapsed = PhysicsDiagQpc() - originalStart;
		diagParticleSyncOriginalQpc.fetch_add(elapsed, std::memory_order_relaxed);
		PhysicsDiagRecordMax(diagParticleSyncOriginalMaxQpc, elapsed);
	}
	const uint64_t patchStart = diagnostics ? PhysicsDiagQpc() : 0;

	auto* particles = reinterpret_cast<PhysXParticle*>(psys[3]);
	if (!g_State.physSceneStepped || !particles)
	{
		if (diagnostics)
		{
			const uint64_t elapsed = PhysicsDiagQpc() - patchStart;
			diagParticleSyncPatchQpc.fetch_add(elapsed, std::memory_order_relaxed);
			PhysicsDiagRecordMax(diagParticleSyncPatchMaxQpc, elapsed);
		}
		return;
	}

	PurgePoses(particlePoses, particlePurge, InterpMaxParticleSystems);
	ParticleSystemPoses& st = particlePoses[reinterpret_cast<uintptr_t>(psys)];
	st.lastSeen = g_State.physClock;
	if (st.fluid != psys[1]) // released with its last particle
	{
		st.fluid = psys[1];
		st.poses.clear();
		st.stepped = 0;
	}

	if (psys[25])
	{
		const uint32_t lastStep = st.step;
		const bool again = lastStep == particleStep;
		st.step = particleStep;
		st.stepped = fetched;
		for (int32_t i = 0; i < fetched; i++)
		{
			const PhysXParticle& p = particles[i];
			ParticlePose* pose = ParticlePoseOf(st, p.Id);
			if (!pose)
				continue;

			if (again && (pose->step == st.step || pose->added))
			{
				if (pose->curr != p.Pos)
				{
					pose->prev = pose->curr = p.Pos;
				}

				if (pose->currVel != p.Vel)
				{
					pose->prevVel = pose->currVel = p.Vel;
				}

				pose->step = st.step;
				pose->added = false;
				continue;
			}

			bool known = pose->added || (pose->step == lastStep && lastStep + 1 == st.step);
			bool blend = known && FVector::DistSquared(pose->curr, p.Pos) * PhysXScale * PhysXScale <= InterpSnapDistSq;
			pose->prev = blend ? pose->curr : p.Pos;
			pose->prevVel = blend ? pose->currVel : p.Vel;
			pose->curr = p.Pos;
			pose->currVel = p.Vel;
			pose->step = st.step;
			pose->added = false;
		}
	}

	const int32_t count = static_cast<int32_t>(psys[11]);
	for (int32_t i = std::max(fetched, 0); i < count; i++)
	{
		ParticlePose* pose = ParticlePoseOf(st, particles[i].Id);
		if (pose)
		{
			pose->prev = pose->curr = particles[i].Pos;
			pose->prevVel = pose->currVel = particles[i].Vel;
			pose->added = true;
		}
	}
	if (diagnostics)
	{
		const uint64_t elapsed = PhysicsDiagQpc() - patchStart;
		diagParticleSyncPatchQpc.fetch_add(elapsed, std::memory_order_relaxed);
		PhysicsDiagRecordMax(diagParticleSyncPatchMaxQpc, elapsed);
	}
}

static void __fastcall PhysXParticleTick_Hook(uint32_t* psys, void*, float DeltaTime)
{
	const bool diagnostics = PhysicsDiagnostics;
	if (diagnostics)
		diagParticleTickCalls.fetch_add(1, std::memory_order_relaxed);
	auto it = particlePoses.end();
	if (g_State.physSceneStepped && particleAlpha < 1.0f)
	{
		it = particlePoses.find(reinterpret_cast<uintptr_t>(psys));
	}

	auto* particles = reinterpret_cast<PhysXParticle*>(psys[3]);
	if (it == particlePoses.end() || it->second.step != particleStep || it->second.fluid != psys[1] || !particles)
	{
		const uint64_t originalStart = diagnostics ? PhysicsDiagQpc() : 0;
		PhysXParticleTick.unsafe_thiscall<void>(psys, DeltaTime);
		if (diagnostics)
		{
			const uint64_t elapsed = PhysicsDiagQpc() - originalStart;
			diagParticleOriginalQpc.fetch_add(elapsed, std::memory_order_relaxed);
			PhysicsDiagRecordMax(diagParticleOriginalMaxQpc, elapsed);
		}
		return;
	}

	ParticleSystemPoses& st = it->second;
	const int32_t count = std::min(st.stepped, static_cast<int32_t>(psys[11]));
	if (diagnostics && count > 0)
		diagParticlesTicked.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
	if (count > 0 && blendedParticles.capacity() < static_cast<size_t>(count))
	{
		blendedParticles.reserve(static_cast<size_t>(count));
	}
	blendedParticles.clear();

	const uint64_t prepStart = diagnostics ? PhysicsDiagQpc() : 0;
	PhysicsBench::PrepareParticleBlend(particles, count, st.poses.data(), st.poses.size(), st.step, particleAlpha, blendedParticles);
	if (diagnostics)
	{
		const uint64_t elapsed = PhysicsDiagQpc() - prepStart;
		diagParticlePrepQpc.fetch_add(elapsed, std::memory_order_relaxed);
		PhysicsDiagRecordMax(diagParticlePrepMaxQpc, elapsed);
		if (!blendedParticles.empty())
			diagParticleBlendCalls.fetch_add(1, std::memory_order_relaxed);
		diagParticlesBlended.fetch_add(blendedParticles.size(), std::memory_order_relaxed);
	}

	const uint64_t originalStart = diagnostics ? PhysicsDiagQpc() : 0;
	PhysXParticleTick.unsafe_thiscall<void>(psys, DeltaTime);
	if (diagnostics)
	{
		const uint64_t elapsed = PhysicsDiagQpc() - originalStart;
		diagParticleOriginalQpc.fetch_add(elapsed, std::memory_order_relaxed);
		PhysicsDiagRecordMax(diagParticleOriginalMaxQpc, elapsed);
	}

	const uint64_t restoreStart = diagnostics ? PhysicsDiagQpc() : 0;
	PhysicsBench::RestoreParticleBlend(particles, st.poses.data(), blendedParticles);
	if (diagnostics)
	{
		const uint64_t elapsed = PhysicsDiagQpc() - restoreStart;
		diagParticleRestoreQpc.fetch_add(elapsed, std::memory_order_relaxed);
		PhysicsDiagRecordMax(diagParticleRestoreMaxQpc, elapsed);
	}
}

static void __fastcall PhysXEmitterStepSize_Hook(uint8_t* emitter, void*, float DeltaTime)
{
	PhysXEmitterStepSize.unsafe_thiscall<void>(emitter, DeltaTime);

	AAlicePlayerController* pc = g_State.AlicePlayerController;
	if (g_State.physSceneStepped && pc && pc->WorldInfo)
	{
		*reinterpret_cast<float*>(emitter + 0x48) = std::min(DeltaTime, pc->WorldInfo->MaxPhysicsDeltaTime);
	}
}

void InstallPhysXStepping()
{
	static bool installed = false;
	if (installed) return;
	installed = true;

	InstallPhysXThreadDiagnostics();

	TickWorldRBPhys = HookHelper::CreateHook((void*)GetAddress(Addr::TickWorldRBPhys), &TickWorldRBPhys_Hook);
	AddRBGravAndDamping = HookHelper::CreateHook((void*)GetAddress(Addr::AddRBGravAndDamping), &AddRBGravAndDamping_Hook);
	GetUnrealWorldTM = HookHelper::CreateHook((void*)GetAddress(Addr::GetUnrealWorldTM), &GetUnrealWorldTM_Hook);
	ApexBoneWrite = HookHelper::CreateHook((void*)GetAddress(Addr::ApexBoneBufferWrite), &ApexBoneWrite_Hook);
	ApexClothWrite = HookHelper::CreateHook((void*)GetAddress(Addr::ApexClothVertexWrite), &ApexClothWrite_Hook);
	PhysXParticleSync = HookHelper::CreateHook((void*)GetAddress(Addr::PhysXParticleSync), &PhysXParticleSync_Hook);
	PhysXParticleTick = HookHelper::CreateHook((void*)GetAddress(Addr::PhysXParticleTick), &PhysXParticleTick_Hook);
	PhysXEmitterStepSize = HookHelper::CreateHook((void*)GetAddress(Addr::PhysXEmitterStepSize), &PhysXEmitterStepSize_Hook);
	SkelMeshCPUSkinData = HookHelper::CreateHook((void*)GetAddress(Addr::SkelMeshCPUSkinData), &SkelMeshCPUSkinData_Hook);
}

void ApplyFixHighFPSPhysX()
{
	if (!FixHighFPSPhysX) return;

	InstallPhysXStepping();
	ragdollInterpInvalidate = safetyhook::create_mid(GetAddress(Addr::RagdollTransition), OnRagdollTransition);
}
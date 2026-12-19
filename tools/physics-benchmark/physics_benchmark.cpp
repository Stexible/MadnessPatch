#include "../../include/PhysicsBenchKernels.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

struct Vec3
{
	float X = 0, Y = 0, Z = 0;
	Vec3 operator-(const Vec3& b) const { return { X-b.X, Y-b.Y, Z-b.Z }; }
	Vec3 operator+(const Vec3& b) const { return { X+b.X, Y+b.Y, Z+b.Z }; }
	Vec3 operator*(float s) const { return { X*s, Y*s, Z*s }; }
	bool operator==(const Vec3& b) const { return X==b.X && Y==b.Y && Z==b.Z; }
	bool operator!=(const Vec3& b) const { return !(*this==b); }
};

struct Particle { Vec3 Pos, Vel; uint32_t Id = 0; };
struct Pose
{
	Vec3 prev, curr, prevVel, currVel;
	uint32_t step = 1;
	bool added = false;
};

struct Stats
{
	double p50=0, p95=0, p99=0, maximum=0, mean=0;
};

static Stats Summarize(std::vector<double> values)
{
	std::sort(values.begin(), values.end());
	Stats s{};
	if (values.empty()) return s;
	auto percentile=[&](double p) { return values[static_cast<size_t>(std::ceil(p*values.size()))-1]; };
	s.p50=percentile(.50); s.p95=percentile(.95); s.p99=percentile(.99);
	s.maximum=values.back();
	s.mean=std::accumulate(values.begin(),values.end(),0.0)/values.size();
	return s;
}

template<class Setup, class Fn>
static Stats Measure(int warmup, int samples, Setup&& setup, Fn&& fn)
{
	for(int i=0;i<warmup;i++){ setup(); fn(); }
	std::vector<double> us;
	us.reserve(samples);
	for(int i=0;i<samples;i++)
	{
		setup();
		auto a=Clock::now(); fn(); auto b=Clock::now();
		us.push_back(std::chrono::duration<double,std::micro>(b-a).count());
	}
	return Summarize(std::move(us));
}

static void Print(const char* name, size_t units, const Stats& s)
{
	std::cout<<std::left<<std::setw(20)<<name<<std::right<<std::setw(9)<<units
		<<std::fixed<<std::setprecision(2)<<std::setw(11)<<s.mean<<std::setw(11)<<s.p50
		<<std::setw(11)<<s.p95<<std::setw(11)<<s.p99<<std::setw(11)<<s.maximum<<" us\n";
}

static size_t ArgSize(int argc,char**argv,const char* key,size_t fallback)
{
	for(int i=1;i+1<argc;i++) if(std::string(argv[i])==key) return static_cast<size_t>(std::strtoull(argv[i+1],nullptr,10));
	return fallback;
}

int main(int argc,char**argv)
{
	const int samples=static_cast<int>(ArgSize(argc,argv,"--samples",300));
	const int warmup=static_cast<int>(ArgSize(argc,argv,"--warmup",40));
	const size_t particleCount=ArgSize(argc,argv,"--particles",2048);
	const size_t clothVertices=ArgSize(argc,argv,"--cloth",4096);
	if(!samples || !particleCount || !clothVertices || particleCount>65536 || clothVertices>65536)
	{
		std::cerr<<"Usage: physics-benchmark [--samples N] [--warmup N] [--particles N] [--cloth N]\n"
			<<"Limits: samples>0, particles/cloth 1..65536\n"; return 2;
	}

	std::mt19937 rng(0xA11CE);
	std::uniform_real_distribution<float> dist(-1000.0f,1000.0f);
	std::vector<Particle> particles(particleCount);
	std::vector<Pose> poses(particleCount);
	std::vector<int32_t> blended; blended.reserve(particleCount);
	for(size_t i=0;i<particleCount;i++)
	{
		auto v=[&](){return Vec3{dist(rng),dist(rng),dist(rng)};};
		particles[i].Id=static_cast<uint32_t>(i);
		poses[i].prev=v(); poses[i].curr=v(); poses[i].prevVel=v(); poses[i].currVel=v();
		particles[i].Pos=poses[i].curr; particles[i].Vel=poses[i].currVel;
		// Model a mixed live workload: most particles are unchanged, a subset blends.
		if(i%4==0) { particles[i].Pos=poses[i].prev; particles[i].Vel=poses[i].prevVel; }
	}
	std::vector<float> clothPrev(clothVertices*3), clothCurr(clothVertices*3), clothOut(clothVertices*3);
	for(size_t i=0;i<clothPrev.size();i++){clothPrev[i]=dist(rng);clothCurr[i]=dist(rng);}

	std::cout<<"MadnessPatch shared-kernel benchmark v1\n"
		<<"Deterministic input seed: 0xA11CE | samples="<<samples<<" warmup="<<warmup
		<<" | particles="<<particleCount<<" cloth_vertices="<<clothVertices<<"\n"
		<<"Times are kernel-only; PhysX simulation, GPU rendering and driver waits are NOT included.\n\n"
		<<std::left<<std::setw(20)<<"Kernel"<<std::right<<std::setw(9)<<"items"
		<<std::setw(11)<<"mean"<<std::setw(11)<<"p50"<<std::setw(11)<<"p95"<<std::setw(11)<<"p99"<<std::setw(11)<<"max"<<"\n";

	Print("particle prepare",particleCount,Measure(warmup,samples,[&]{
		for(size_t i=0;i<particles.size();i++){ particles[i].Pos=poses[i].curr; particles[i].Vel=poses[i].currVel; if(i%4==0){particles[i].Pos=poses[i].prev;particles[i].Vel=poses[i].prevVel;} }
	},[&]{
		PhysicsBench::PrepareParticleBlend(particles.data(),static_cast<int32_t>(particles.size()),poses.data(),poses.size(),1,0.5f,blended);
	}));
	Print("particle restore",blended.size(),Measure(warmup,samples,[&]{
		for(size_t i=0;i<particles.size();i++){ particles[i].Pos=poses[i].prev; particles[i].Vel=poses[i].prevVel; }
		PhysicsBench::PrepareParticleBlend(particles.data(),static_cast<int32_t>(particles.size()),poses.data(),poses.size(),1,0.5f,blended);
	},[&]{
		PhysicsBench::RestoreParticleBlend(particles.data(),poses.data(),blended);
	}));
	Print("cloth interpolate",clothVertices,Measure(warmup,samples,[]{},[&]{
		PhysicsBench::InterpolateFloat3(clothPrev.data(),clothCurr.data(),0.5f,clothOut.data(),clothOut.size());
	}));
	Print("combined",particleCount+clothVertices,Measure(warmup,samples,[&]{
		for(size_t i=0;i<particles.size();i++){ particles[i].Pos=poses[i].curr; particles[i].Vel=poses[i].currVel; if(i%4==0){particles[i].Pos=poses[i].prev;particles[i].Vel=poses[i].prevVel;} }
	},[&]{
		PhysicsBench::PrepareParticleBlend(particles.data(),static_cast<int32_t>(particles.size()),poses.data(),poses.size(),1,0.5f,blended);
		PhysicsBench::RestoreParticleBlend(particles.data(),poses.data(),blended);
		PhysicsBench::InterpolateFloat3(clothPrev.data(),clothCurr.data(),0.5f,clothOut.data(),clothOut.size());
	}));
	return 0;
}

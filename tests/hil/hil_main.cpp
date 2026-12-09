// Entry point for the hardware-in-the-loop tests.  Finds the system once, then runs the tests.
#include "HilConfig.h"
#include "HilSystem.h"

#include <gtest/gtest.h>

#include <cstring>
#include <iostream>

int main(int argc, char** argv)
{
	using namespace iMS::hil;

	if (!Settings().Parse(argc, argv)) return 2;
	::testing::InitGoogleTest(&argc, argv);

	// Listing tests needs no hardware
	if (::testing::GTEST_FLAG(list_tests)) return RUN_ALL_TESTS();

	Settings().Print();
	std::string why;
	if (!HilSystem::Get().Discover(why)) {
		std::cerr << "[ HIL      ] cannot run: " << why << "\n";
		HilSystem::Get().Release();
		return 1;
	}

	const int result = RUN_ALL_TESTS();
	HilSystem::Get().Release();
	return result;
}

// Hardware-in-the-loop: bulk transfers through the public API, black-box, under v1 and v2.
//
// These load volatile device memory (synthesiser compensation table, controller image memory,
// synthesiser local tone buffer), replacing what the system had loaded until it is restarted.
// They don't change the RF output while it is off, and touch no persistent storage.  They
// only run with --ims-allow-writes (IMS_HIL_ALLOW_WRITES=1).

#include "HilConfig.h"
#include "HilEvents.h"
#include "HilSystem.h"

#include "Compensation.h"
#include "Image.h"
#include "ImageOps.h"
#include "ToneBuffer.h"

#include <gtest/gtest.h>

#include <cmath>

namespace iMS::hil {

	using namespace std::chrono_literals;

	class PublicBulk : public ConnectedTest
	{
	protected:
		void SetUp() override
		{
			if (!Settings().allowWrites) GTEST_SKIP() << "loads device memory; run with --ims-allow-writes";
			ConnectedTest::SetUp();
		}

		// A frequency inside the synthesiser's range, fraction f of the way across it
		double FreqAt(double f) const
		{
			const auto cap = ims->Synth().GetCap();
			const double lo = cap.lowerFrequency, hi = cap.upperFrequency;
			return lo + (hi - lo) * (0.1 + 0.8 * f);
		}
	};

	// Compensation table: every entry different, so a misplaced or misattributed write shows up in
	// the verify.  On v2 each LUT write is a relayed synthesiser request, one at a time
	// (RELAY_MAX_INFLIGHT 1), so this is the heaviest relay traffic the library produces.
	TEST_P(PublicBulk, CompensationTableDownloadAndVerify)
	{
		CompensationTable tbl(ims);
		ASSERT_GT(tbl.size(), 0u);
		std::size_t i = 0;
		for (auto& pt : tbl) {
			pt = CompensationPoint(Percent(static_cast<double>((i * 7) % 100)), Degrees(static_cast<double>((i * 13) % 360)),
				static_cast<unsigned int>(i % 2), 0.0);
			i++;
		}

		CompensationTableDownload dl(ims, tbl);
		EventLog log;
		auto sub = Subscribe(dl, CompensationEvents::Count, log,
			&CompensationTableDownload::CompensationTableDownloadEventSubscribe,
			&CompensationTableDownload::CompensationTableDownloadEventUnsubscribe);

		const auto start = std::chrono::steady_clock::now();
		ASSERT_TRUE(dl.StartDownload());
		const int done = log.WaitForAny({ CompensationEvents::DOWNLOAD_FINISHED, CompensationEvents::DOWNLOAD_FAILED }, 180s);
		ASSERT_NE(done, -1) << "download didn't finish";
		ASSERT_EQ(done, CompensationEvents::DOWNLOAD_FINISHED)
			<< "download failed: " << log.Count(CompensationEvents::DOWNLOAD_ERROR) << " message errors";
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		std::cout << "  " << tbl.size() << "-entry compensation table downloaded in " << ms << " ms\n";
		EXPECT_EQ(log.Count(CompensationEvents::DOWNLOAD_ERROR), 0);

		ASSERT_TRUE(dl.StartVerify());
		const int v = log.WaitForAny({ CompensationEvents::VERIFY_SUCCESS, CompensationEvents::VERIFY_FAIL }, 180s);
		ASSERT_NE(v, -1) << "verify didn't finish";
		EXPECT_EQ(v, CompensationEvents::VERIFY_SUCCESS)
			<< "verify failed with " << (log.Ints(CompensationEvents::VERIFY_FAIL).empty() ? 0 : log.Ints(CompensationEvents::VERIFY_FAIL)[0]) << " errors";
	}

	// Image download: on Ethernet the data goes by TFTP, but the image-table setup (CTRLR_IMGIDX,
	// including the "add" response that carries the new index in ADDR) uses the message channel
	TEST_P(PublicBulk, ImageDownloadVerifyAndErase)
	{
		Image img("HIL test");
		for (int i = 0; i < 2000; i++)
			img.AddPoint(ImagePoint(FAP(FreqAt((i % 100) / 100.0), 10.0 + (i % 50), static_cast<double>(i % 360))));

		ImageDownload dl(ims, img);
		EventLog log;
		auto sub = Subscribe(dl, DownloadEvents::Count, log, &ImageDownload::ImageDownloadEventSubscribe, &ImageDownload::ImageDownloadEventUnsubscribe);

		ASSERT_TRUE(dl.StartDownload());
		const int done = log.WaitForAny({ DownloadEvents::DOWNLOAD_FINISHED, DownloadEvents::DOWNLOAD_FAIL_MEMORY_FULL,
			DownloadEvents::DOWNLOAD_FAIL_TRANSFER_ABORT }, 120s);
		ASSERT_NE(done, -1) << "download didn't finish";
		ASSERT_EQ(done, DownloadEvents::DOWNLOAD_FINISHED);
		EXPECT_EQ(log.Count(DownloadEvents::DOWNLOAD_ERROR), 0);

		ASSERT_TRUE(dl.StartVerify());
		const int v = log.WaitForAny({ DownloadEvents::VERIFY_SUCCESS, DownloadEvents::VERIFY_FAIL }, 120s);
		ASSERT_NE(v, -1) << "verify didn't finish";
		EXPECT_EQ(v, DownloadEvents::VERIFY_SUCCESS);

		// The image is in the table, then erase it again
		ImageTableViewer itv(ims);
		bool found = false;
		for (int k = 0; k < itv.Entries(); k++) {
			if (itv[k].Matches(img)) {
				found = true;
				EXPECT_EQ(itv[k].NPts(), 2000);
				EXPECT_TRUE(itv.Erase(static_cast<std::size_t>(k)));
				break;
			}
		}
		EXPECT_TRUE(found) << "downloaded image not in the image table";
	}

	TEST_P(PublicBulk, ToneBufferDownloads)
	{
		ToneBuffer tb(TBEntry(FAP(FreqAt(0.5), 0.0, 0.0)), "HIL test");
		iMS::ToneBufferDownload dl(ims, tb);
		EventLog log;
		auto sub = Subscribe(dl, ToneBufferEvents::Count, log,
			&iMS::ToneBufferDownload::ToneBufferDownloadEventSubscribe, &iMS::ToneBufferDownload::ToneBufferDownloadEventUnsubscribe);

		ASSERT_TRUE(dl.StartDownload());
		ASSERT_TRUE(log.WaitFor(ToneBufferEvents::DOWNLOAD_FINISHED, 1, 60s))
			<< log.Count(ToneBufferEvents::DOWNLOAD_ERROR) << " download errors";
		EXPECT_EQ(log.Count(ToneBufferEvents::DOWNLOAD_ERROR), 0);
	}

	// An interrupt from the device reaches the application.  The image player learns that playback
	// has ended only from the controller's SINGLE_IMAGE_FINISHED interrupt (iMSP firmware after
	// revision 46), so IMAGE_FINISHED arriving proves the interrupt got through: on v1 over the
	// connect-back to port 28245, on v2 inline on the message connection (with a device that
	// advertises PVER 2 in discovery the library opens no interrupt port at all).  Amplitude 0
	// throughout, so the RF output doesn't change.
	TEST_P(PublicBulk, ImagePlaybackFinishedInterrupt)
	{
		constexpr int Points = 1000;
		constexpr double ClockKHz = 1.0;   // 1000 points at 1 kHz: about 1 s of playback
		Image img("HIL interrupt test");
		for (int i = 0; i < Points; i++)
			img.AddPoint(ImagePoint(FAP(FreqAt((i % 100) / 100.0), 0.0, 0.0)));
		img.ClockRate(kHz(ClockKHz));

		{
			ImageDownload dl(ims, img);
			EventLog log;
			auto sub = Subscribe(dl, DownloadEvents::Count, log, &ImageDownload::ImageDownloadEventSubscribe, &ImageDownload::ImageDownloadEventUnsubscribe);
			ASSERT_TRUE(dl.StartDownload());
			ASSERT_EQ(log.WaitForAny({ DownloadEvents::DOWNLOAD_FINISHED, DownloadEvents::DOWNLOAD_FAIL_MEMORY_FULL,
				DownloadEvents::DOWNLOAD_FAIL_TRANSFER_ABORT }, 120s), DownloadEvents::DOWNLOAD_FINISHED);
		}

		{
			ImagePlayer player(ims, img, ImagePlayer::PlayConfiguration(ImagePlayer::Repeats::NONE));
			EventLog log;
			// Subscribing to IMAGE_FINISHED enables the controller's image-finished interrupt
			auto sub = Subscribe(player, ImagePlayerEvents::Count, log, &ImagePlayer::ImagePlayerEventSubscribe, &ImagePlayer::ImagePlayerEventUnsubscribe);

			const auto start = std::chrono::steady_clock::now();
			ASSERT_TRUE(player.Play());
			const bool finished = log.WaitFor(ImagePlayerEvents::IMAGE_FINISHED, 1, 10s);
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			EXPECT_TRUE(finished) << "no IMAGE_FINISHED within 10 s: the image-finished interrupt didn't reach the library";
			if (finished) {
				std::cout << "  " << Points << "-point image at " << ClockKHz << " kHz: IMAGE_FINISHED after " << ms << " ms\n";
				// Not before the image could have played
				EXPECT_GE(ms, static_cast<long long>(0.8 * Points / ClockKHz));
				EXPECT_EQ(log.Count(ImagePlayerEvents::IMAGE_FINISHED), 1);
			}
			if (!finished) player.Stop(ImagePlayer::StopStyle::IMMEDIATELY);
		}

		// Erase the image again
		ImageTableViewer itv(ims);
		for (int k = 0; k < itv.Entries(); k++) {
			if (itv[k].Matches(img)) {
				EXPECT_TRUE(itv.Erase(static_cast<std::size_t>(k)));
				break;
			}
		}
	}

	INSTANTIATE_TEST_SUITE_P(Hil, PublicBulk, ::testing::Values(Protocol::V1, Protocol::V2), ProtocolParamName);

}

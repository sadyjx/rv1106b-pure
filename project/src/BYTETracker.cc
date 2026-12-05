#include "BYTETracker.h"
#include <cstdlib>
#include <fstream>
#define EIGEN_DONT_ALIGN
#define EIGEN_DONT_VECTORIZE
#define EIGEN_NO_DEBUG
#include "../Eigen/Dense"
BYTETracker::BYTETracker(int frame_rate, int track_buffer)
{
	track_thresh = 0.3;
	high_thresh = 0.4;
	match_thresh = 0.8;

	frame_id = 0;
	max_time_lost = int(frame_rate / 30.0 * track_buffer);
}

BYTETracker::~BYTETracker()
{
}

 std::vector<STrack, Eigen::aligned_allocator<STrack>> BYTETracker::update(const  std::vector<detect_result>& objects)
{

	////////////////// Step 1: Get detections //////////////////
	this->frame_id++;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> activated_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> refind_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> removed_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> lost_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> detections;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> detections_low;

	 std::vector<STrack, Eigen::aligned_allocator<STrack>> detections_cp;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> tracked_stracks_swap;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> resa, resb;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> output_stracks;

	 std::vector<STrack*> unconfirmed;
	 std::vector<STrack*> tracked_stracks;
	 std::vector<STrack*> strack_pool;
	 std::vector<STrack*> r_tracked_stracks;

	if (objects.size() > 0)
	{
		for (int i = 0; i < objects.size(); i++)
		{
			 std::vector<float> tlbr_;
			tlbr_.resize(4);
            tlbr_[0] = objects[i].box.x;
            tlbr_[1] = objects[i].box.y;
            tlbr_[2] = objects[i].box.x + objects[i].box.width;
            tlbr_[3] = objects[i].box.y + objects[i].box.height;

            float score = objects[i].confidence;

			STrack strack(STrack::tlbr_to_tlwh(tlbr_), score);
			if (score >= track_thresh)
			{
				detections.push_back(strack);
			}
			else
			{
				detections_low.push_back(strack);
			}
			
		}
	}
	// printf("111111111111111111111");

	// Add newly detected tracklets to tracked_stracks
	for (int i = 0; i < this->tracked_stracks.size(); i++)








	
	{
		if (!this->tracked_stracks[i].is_activated)
			unconfirmed.push_back(&this->tracked_stracks[i]);
		else
			tracked_stracks.push_back(&this->tracked_stracks[i]);
	}
	// printf("222222222222222");
	////////////////// Step 2: First association, with IoU //////////////////
	strack_pool = joint_stracks(tracked_stracks, this->lost_stracks);
	STrack::multi_predict(strack_pool, this->kalman_filter);

	 std::vector< std::vector<float> > dists;
	int dist_size = 0, dist_size_size = 0;
	dists = iou_distance(strack_pool, detections, dist_size, dist_size_size);

	 std::vector< std::vector<int> > matches;
	 std::vector<int> u_track, u_detection;
	linear_assignment(dists, dist_size, dist_size_size, match_thresh, matches, u_track, u_detection);
	// printf("3333333333333333");
	for (int i = 0; i < matches.size(); i++)
	{
		STrack *track = strack_pool[matches[i][0]];
		STrack *det = &detections[matches[i][1]];
		if (track->state == TrackState::Tracked)
		{
			track->update(*det, this->frame_id);
			activated_stracks.push_back(*track);
		}
		else
		{
			track->re_activate(*det, this->frame_id, false);
			refind_stracks.push_back(*track);
		}
	}
	// printf("444444444444");
	////////////////// Step 3: Second association, using low score dets //////////////////
	for (int i = 0; i < u_detection.size(); i++)
	{
		detections_cp.push_back(detections[u_detection[i]]);
	}
	detections.clear();
	detections.assign(detections_low.begin(), detections_low.end());
	
	for (int i = 0; i < u_track.size(); i++)
	{
		if (strack_pool[u_track[i]]->state == TrackState::Tracked)
		{
			r_tracked_stracks.push_back(strack_pool[u_track[i]]);
		}
	}
	// printf("5555555555555555");
	dists.clear();
	dists = iou_distance(r_tracked_stracks, detections, dist_size, dist_size_size);

	matches.clear();
	u_track.clear();
	u_detection.clear();
	linear_assignment(dists, dist_size, dist_size_size, 0.5, matches, u_track, u_detection);
	// printf("66666666666666");
	for (int i = 0; i < matches.size(); i++)
	{
		STrack *track = r_tracked_stracks[matches[i][0]];
		STrack *det = &detections[matches[i][1]];
		if (track->state == TrackState::Tracked)
		{
			track->update(*det, this->frame_id);
			activated_stracks.push_back(*track);
		}
		else
		{
			track->re_activate(*det, this->frame_id, false);
			refind_stracks.push_back(*track);
		}
	}
	// printf("77777777777777777777");
	for (int i = 0; i < u_track.size(); i++)
	{
		STrack *track = r_tracked_stracks[u_track[i]];
		if (track->state != TrackState::Lost)
		{
			track->mark_lost();
			lost_stracks.push_back(*track);
		}
	}
	// printf("88888888888888");
	// Deal with unconfirmed tracks, usually tracks with only one beginning frame
	detections.clear();
	detections.assign(detections_cp.begin(), detections_cp.end());

	dists.clear();
	dists = iou_distance(unconfirmed, detections, dist_size, dist_size_size);

	matches.clear();
	 std::vector<int> u_unconfirmed;
	u_detection.clear();
	linear_assignment(dists, dist_size, dist_size_size, 0.7, matches, u_unconfirmed, u_detection);

	for (int i = 0; i < matches.size(); i++)
	{
		unconfirmed[matches[i][0]]->update(detections[matches[i][1]], this->frame_id);
		activated_stracks.push_back(*unconfirmed[matches[i][0]]);
	}

	for (int i = 0; i < u_unconfirmed.size(); i++)
	{
		STrack *track = unconfirmed[u_unconfirmed[i]];
		track->mark_removed();
		removed_stracks.push_back(*track);
	}
	// printf("99999999999999");
	////////////////// Step 4: Init new stracks //////////////////
	for (int i = 0; i < u_detection.size(); i++)
	{
		STrack *track = &detections[u_detection[i]];
		if (track->score < this->high_thresh)
			continue;
		track->activate(this->kalman_filter, this->frame_id);
		activated_stracks.push_back(*track);
	}

	////////////////// Step 5: Update state //////////////////
	for (int i = 0; i < this->lost_stracks.size(); i++)
	{
		if (this->frame_id - this->lost_stracks[i].end_frame() > this->max_time_lost)
		{
			this->lost_stracks[i].mark_removed();
			removed_stracks.push_back(this->lost_stracks[i]);
		}
	}
	
	for (int i = 0; i < this->tracked_stracks.size(); i++)
	{
		if (this->tracked_stracks[i].state == TrackState::Tracked)
		{
			tracked_stracks_swap.push_back(this->tracked_stracks[i]);
		}
	}
	this->tracked_stracks.clear();
	this->tracked_stracks.assign(tracked_stracks_swap.begin(), tracked_stracks_swap.end());

	this->tracked_stracks = joint_stracks(this->tracked_stracks, activated_stracks);
	this->tracked_stracks = joint_stracks(this->tracked_stracks, refind_stracks);

	//std::cout << activated_stracks.size() << std::endl;

	this->lost_stracks = sub_stracks(this->lost_stracks, this->tracked_stracks);
	for (int i = 0; i < lost_stracks.size(); i++)
	{
		this->lost_stracks.push_back(lost_stracks[i]);
	}

	this->lost_stracks = sub_stracks(this->lost_stracks, this->removed_stracks);
	for (int i = 0; i < removed_stracks.size(); i++)
	{
		this->removed_stracks.push_back(removed_stracks[i]);
	}
	// removed_stracks 只用来从 lost_stracks 里剔掉刚移除的轨迹，只要最近几帧的。原实现只增不减：一条约 750 B，
	// 每帧 sub_stracks 还要整表建 map，主程序不重启就一直涨（这块板约 2400 条/天）。超过上限留最新的一半：
	// 上限 2000、留 1000（ultralytics 也是裁到 1000），成批裁，免得每帧搬。RV_TEST_TRACK_TRIM=<上限> 测试用，
	// 不小于 100：主机上 6 万帧人造序列，上限 20 起输出和不裁完全一致，上限 10 就会改变跟踪结果。
	static const size_t removed_max = []() {
		const char* s = std::getenv("RV_TEST_TRACK_TRIM");
		const int   v = s ? std::atoi(s) : 0;
		return v > 0 ? static_cast<size_t>(v < 100 ? 100 : v) : static_cast<size_t>(2000);
	}();
	if (this->removed_stracks.size() > removed_max)
		this->removed_stracks.erase(this->removed_stracks.begin(), this->removed_stracks.end() - removed_max / 2);
	
	remove_duplicate_stracks(resa, resb, this->tracked_stracks, this->lost_stracks);

	this->tracked_stracks.clear();
	this->tracked_stracks.assign(resa.begin(), resa.end());
	this->lost_stracks.clear();
	this->lost_stracks.assign(resb.begin(), resb.end());
	
	for (int i = 0; i < this->tracked_stracks.size(); i++)
	{
		if (this->tracked_stracks[i].is_activated)
		{
			output_stracks.push_back(this->tracked_stracks[i]);
		}
	}
	return output_stracks;
}

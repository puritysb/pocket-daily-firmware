#include "daily_message.h"

#include <iterator>

namespace PocketDaily::DailyMessage {
namespace {

constexpr const char* KOREAN_SIGNS[] = {"쥐띠 운세",     "소띠 운세", "호랑이띠 운세", "토끼띠 운세",
                                        "용띠 운세",     "뱀띠 운세", "말띠 운세",     "양띠 운세",
                                        "원숭이띠 운세", "닭띠 운세", "개띠 운세",     "돼지띠 운세"};
constexpr const char* ANIMAL_SIGNS[] = {"Rat",   "Ox",   "Tiger",  "Rabbit",  "Dragon", "Snake",
                                        "Horse", "Goat", "Monkey", "Rooster", "Dog",    "Pig"};
constexpr const char* STAR_SIGNS[] = {"Aries", "Taurus",  "Gemini",      "Cancer",    "Leo",      "Virgo",
                                      "Libra", "Scorpio", "Sagittarius", "Capricorn", "Aquarius", "Pisces"};

struct BilingualLine {
  const char* korean;
  const char* english;
};

// Traditional Korean proverbs, paired with an English rendering for readers
// without a Hangul font.
constexpr BilingualLine KOREAN_QUOTES[] = {
    {"천 리 길도 한 걸음부터.", "A thousand-mile journey begins with one step."},
    {"티끌 모아 태산.", "Gather grains of dust and you can make a mountain."},
    {"가는 말이 고와야 오는 말이 곱다.", "Speak kindly and kindness will come back to you."},
    {"고생 끝에 낙이 온다.", "Joy comes after hardship."},
    {"급할수록 돌아가라.", "The greater the hurry, the more reason to take the long way."},
    {"구슬이 서 말이라도 꿰어야 보배.", "Even a sack of beads must be strung to become a treasure."},
    {"시작이 반이다.", "Getting started is half the work."},
    {"윗물이 맑아야 아랫물이 맑다.", "Clear water upstream makes clear water downstream."},
    {"백지장도 맞들면 낫다.", "Even a sheet of paper is easier to lift together."},
    {"금강산도 식후경.", "Even the finest view can wait until after a meal."},
    {"쇠뿔도 단김에 빼라.", "Do it while the iron is hot."},
    {"원숭이도 나무에서 떨어진다.", "Even monkeys fall from trees."},
    {"하늘이 무너져도 솟아날 구멍이 있다.", "Even if the sky falls, there is a way out."},
    {"낮말은 새가 듣고 밤말은 쥐가 듣는다.", "Birds hear by day and mice hear by night."},
    {"세 살 버릇 여든까지 간다.", "Habits picked up at three can last until eighty."},
    {"벼는 익을수록 고개를 숙인다.", "The riper the rice, the lower it bows."},
};

constexpr const char* ENGLISH_QUOTES[] = {
    "A stitch in time saves nine.",
    "Well begun is half done.",
    "Still waters run deep.",
    "Many hands make light work.",
    "Where there is a will, there is a way.",
    "A rolling stone gathers no moss.",
    "Actions speak louder than words.",
    "Practice makes perfect.",
    "Slow and steady wins the race.",
    "Look before you leap.",
    "Better late than never.",
    "The early bird catches the worm.",
    "Make hay while the sun shines.",
    "All that glitters is not gold.",
    "A friend in need is a friend indeed.",
    "A smooth sea never made a skilled sailor.",
};

// Original lighthearted fortunes. Each sign starts at a different position
// in the rotation. Adjacent days and signs never select the same line.
constexpr BilingualLine FORTUNES[] = {
    {"미뤄 둔 일 하나를 끝내면 마음이 가벼워질 거예요.",
     "Finish one lingering task and the rest of the day may feel lighter."},
    {"오래 떠올리지 못한 사람에게 안부를 건네 보세요.", "A note to an old friend may start a welcome conversation."},
    {"정해 둔 순서를 바꾸면 막혔던 일이 풀릴지도 몰라요.",
     "Changing the order of your plans may loosen a stubborn knot."},
    {"한 번 더 물어보면 놓친 이야기가 들릴 거예요.",
     "A follow-up question may reveal the part of the story you missed."},
    {"잠깐 밖을 걸으면 좋은 생각이 따라올지도 몰라요.", "A short walk may bring a thought worth keeping."},
    {"서두르지 않고 고른 한 가지가 오래 마음에 남을 거예요.", "A choice made slowly may be the one you value most."},
    {"먼저 손을 내밀면 생각보다 수월하게 일이 풀릴 거예요.",
     "Offering a hand first may make the next step easier for everyone."},
    {"평소와 다른 길에서 작은 즐거움을 발견할 거예요.", "An unfamiliar route may hold a small delight."},
    {"망설이던 계획을 말로 꺼내면 다음 단계가 보일 거예요.", "Saying your plan out loud may clarify what to do next."},
    {"기다리는 시간에 읽은 한 문장이 오래 남을 거예요.", "A sentence you read while waiting may stay with you."},
    {"잠시 멈추고 보면 이미 가까이에 답이 있을지도 몰라요.", "Pause for a moment and the answer may be close at hand."},
    {"작은 약속 하나를 지키면 하루가 한결 든든해질 거예요.",
     "Keeping one small promise may give your day a firmer footing."},
    {"익숙한 일에 새 방법을 써 볼 기회가 생길 거예요.", "A familiar task may give you a chance to try a new method."},
    {"먼저 이야기를 들어 주면 뜻밖에 마음이 통할 거예요.",
     "Listening first may help you find unexpected common ground."},
    {"빈 시간을 그대로 두면 마음 쓰고 싶던 일이 떠오를 거예요.",
     "Leaving a gap in your plans may make room for something you care about."},
    {"고마웠던 일을 구체적으로 이야기하면 좋은 대화가 이어질 거예요.",
     "Naming exactly what you appreciated may lead to a good conversation."},
    {"책상 한쪽을 비우면 시작하기 쉬워질 거예요.", "Clearing a corner of your desk may make it easier to begin."},
    {"오늘 적어 둔 짧은 메모가 내일의 실마리가 될 거예요.", "A quick note today may be the clue you need tomorrow."},
    {"도움을 청하면 혼자서는 떠올리기 어려운 답을 만날 거예요.",
     "Asking for help may uncover an answer you would not find alone."},
    {"작게 시험해 본 일이 의외로 잘 맞을지도 몰라요.", "A small experiment may suit you better than expected."},
    {"오래 보관한 물건에서 반가운 기억을 만날 거예요.",
     "Something you have kept for years may bring back a welcome memory."},
    {"맡은 일을 나누면 둘 다 훨씬 편해질 거예요.", "Sharing a task may give both of you some breathing room."},
    {"새로 들은 이름이나 단어가 나중에 흥미로운 곳으로 이끌 거예요.",
     "A new name or word may lead you somewhere interesting later."},
    {"하루를 마치기 전에 돌아보면 잘한 일이 하나쯤 눈에 띌 거예요.",
     "Before the day ends, look back for one thing you did well."},
};

}  // namespace

int32_t calendarDay(uint32_t date) {
  const int year = date / 10000;
  const unsigned month = date / 100 % 100;
  const unsigned day = date % 100;
  static constexpr unsigned starts[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365};
  if (year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1) return -1;
  const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
  if (day > starts[month] - starts[month - 1] + (month == 2 && leap)) return -1;
  const int previous = year - 1;
  return previous * 365 + previous / 4 - previous / 100 + previous / 400 + static_cast<int>(starts[month - 1] + day) +
         (month > 2 && leap);
}

Message forDay(int code, int32_t day) {
  if (!validCode(code) || code == 0) return {};
  const bool korean = code == 1 || (code >= 3 && code <= 14);
  if (day < 0) return {};
  const auto index = static_cast<uint32_t>(day);
  if (code == 1) {
    const auto& line = KOREAN_QUOTES[index % std::size(KOREAN_QUOTES)];
    return {"오늘의 명언", line.korean, "Daily quote", line.english};
  }
  if (code == 2) return {"Daily quote", ENGLISH_QUOTES[index % std::size(ENGLISH_QUOTES)]};
  const auto sign = static_cast<unsigned>(code - (korean ? 3 : 15));
  const auto& line = FORTUNES[(index + sign + (korean ? 0 : 12)) % std::size(FORTUNES)];
  if (korean) return {KOREAN_SIGNS[sign], line.korean, ANIMAL_SIGNS[sign], line.english};
  return {STAR_SIGNS[sign], line.english};
}

}  // namespace PocketDaily::DailyMessage

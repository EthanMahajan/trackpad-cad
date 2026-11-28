using System;
using SolidWorks.Interop.sldworks;

namespace TrackpadCAD
{
    internal sealed class SolidWorksOrbit
    {
        private Point? pivot;

        internal void Reset() { pivot = null; }

        internal void Apply(IModelDoc2 document, IModelView view, IMathUtility math, NavigationSettings settings,
                            double yaw, double pitch)
        {
            if (settings.Style == OrbitStyle.Free && settings.Center == OrbitCenter.View)
            {
                view.RotateAboutCenter(pitch, yaw);
                return;
            }

            var orientation = (double[])view.Orientation3.ArrayData;
            var right = new Point(orientation[0], orientation[3], orientation[6]);
            var up = new Point(orientation[1], orientation[4], orientation[7]);
            var back = new Point(orientation[2], orientation[5], orientation[8]);
            var translation = new Point((double[])view.Translation3.ArrayData);
            double scale = view.Scale2;
            if (!(scale > 0) || double.IsInfinity(scale))
                return;

            if (!pivot.HasValue)
            {
                Point? center = settings.Center == OrbitCenter.View ? null : ResolveModelPivot(document, settings.Center);
                // In view coordinates the screen center is X=Y=0. Use the view plane for its depth.
                pivot = center ?? (right * translation.X + up * translation.Y + back * translation.Z) * (-1 / scale);
            }
            var centerWorld = pivot.Value;
            var previous = new Point(right.Dot(centerWorld), up.Dot(centerWorld), back.Dot(centerWorld));

            if (settings.Style == OrbitStyle.Free)
            {
                // Same screen axes as RotateAboutCenter, with an explicit model-space pivot.
                yaw = -yaw;
                pitch = -pitch;
                back = back.Rotate(right, pitch).Rotate(up, yaw);
                right = right.Rotate(up, yaw);
            }
            else
            {
                var modelUp = settings.Style == OrbitStyle.ConstrainedZ ? new Point(0, 0, 1) : new Point(0, 1, 0);
                Constrain(ref right, ref back, modelUp, yaw, pitch);
            }
            up = back.Cross(right);

            var rotated = new Point(right.Dot(centerWorld), up.Dot(centerWorld), back.Dot(centerWorld));
            var compensated = translation + (previous - rotated) * scale;
            var rotation = (MathTransform)math.CreateTransform(new double[]
            {
                right.X, up.X, back.X, right.Y, up.Y, back.Y, right.Z, up.Z, back.Z,
                0, 0, 0, 1, 0, 0, 0
            });
            var offset = (MathVector)math.CreateVector(new[] { compensated.X, compensated.Y, compensated.Z });
            view.Orientation3 = rotation;
            view.Translation3 = offset;
        }

        internal static void Constrain(ref Point right, ref Point back, Point modelUp, double yaw, double pitch)
        {
            // As in the Fusion backend, retain the current heading at a top or bottom view.
            double vertical = back.Dot(modelUp);
            var horizontal = back - modelUp * vertical;
            double length = Math.Sqrt(horizontal.Dot(horizontal));
            var heading = length > 1e-10 ? horizontal * (1 / length) : right.Cross(modelUp).Unit();
            heading = heading.Rotate(modelUp, -yaw);
            double limit = 89.9 * Math.PI / 180;
            double elevation = Math.Max(-limit, Math.Min(limit, Math.Atan2(vertical, length) + pitch));
            back = heading * Math.Cos(elevation) + modelUp * Math.Sin(elevation);
            right = modelUp.Cross(heading).Unit();
        }

        private static Point? ResolveModelPivot(IModelDoc2 document, OrbitCenter center)
        {
            try
            {
                if (center == OrbitCenter.Selection)
                {
                    var selection = document.ISelectionManager;
                    for (int i = selection.GetSelectedObjectCount2(-1); i >= 1; --i)
                    {
                        int type = selection.GetSelectedObjectType3(i, -1);
                        if (type < 1 || type > 3) // Edge, face, or vertex.
                            continue;
                        var position = selection.GetSelectionPoint2(i, -1) as double[];
                        if (FinitePoint(position, 0))
                            return new Point(position);
                    }
                }

                var part = document as IPartDoc;
                var assembly = document as IAssemblyDoc;
                // Part box stays in meters. Assembly option 0 excludes planes and sketches.
                var box = (part != null ? part.GetPartBox(true) : assembly == null ? null : assembly.GetBox(0)) as double[];
                if (FinitePoint(box, 0) && FinitePoint(box, 3))
                    return (new Point(box) + new Point(box[3], box[4], box[5])) * 0.5;
            }
            catch (System.Runtime.InteropServices.COMException)
            {
                // Geometry can be temporarily unavailable during a rebuild or preview.
            }
            return null;
        }

        private static bool FinitePoint(double[] data, int start)
        {
            if (data == null || data.Length < start + 3)
                return false;
            for (int i = start; i < start + 3; ++i)
                if (double.IsNaN(data[i]) || double.IsInfinity(data[i]))
                    return false;
            return true;
        }

        internal struct Point
        {
            internal readonly double X, Y, Z;
            internal Point(double x, double y, double z) { X = x; Y = y; Z = z; }
            internal Point(double[] values) : this(values[0], values[1], values[2]) { }
            public static Point operator +(Point a, Point b) { return new Point(a.X + b.X, a.Y + b.Y, a.Z + b.Z); }
            public static Point operator -(Point a, Point b) { return new Point(a.X - b.X, a.Y - b.Y, a.Z - b.Z); }
            public static Point operator *(Point a, double factor) { return new Point(a.X * factor, a.Y * factor, a.Z * factor); }
            internal double Dot(Point a) { return X * a.X + Y * a.Y + Z * a.Z; }
            internal Point Cross(Point a) { return new Point(Y * a.Z - Z * a.Y, Z * a.X - X * a.Z, X * a.Y - Y * a.X); }
            internal Point Unit() { return this * (1 / Math.Sqrt(Dot(this))); }
            internal Point Rotate(Point axis, double angle)
            {
                double cosine = Math.Cos(angle);
                return this * cosine + axis.Cross(this) * Math.Sin(angle) + axis * (axis.Dot(this) * (1 - cosine));
            }
        }
    }
}
